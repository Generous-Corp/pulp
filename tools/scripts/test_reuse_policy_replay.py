#!/usr/bin/env python3
"""Tests for tools/scripts/reuse_policy_replay.py and its collector, reuse_replay_collect.py.

What must hold:
- every named scenario fixture scores to its stated verdict, and all nine
  scenarios from the design plus the inert-drift rules are present;
- a group test that FAILED (after until-pass:2) and that a policy skips is a
  false skip, and a policy with one is UNSAFE and makes `score` exit 1;
- a skipped fail-then-pass test is a flake-skip, never a false skip;
- a pair lacking what a policy needs runs everything: it lowers coverage and
  is never counted as a skip;
- the job-log parser takes the final outcome and counts attempts across the
  retry lines ctest prints without a counter, and reads the receipt verdict
  from the rendered notice, never from the step script that echoes it;
- registered seams without a decision function refuse to score;
- `collect` exits 1 when it finds no merge groups or no PR-head pairs
  (`--groups-only` needs no PR-head pairs);

Run:
    python3 tools/scripts/test_reuse_policy_replay.py
"""
from __future__ import annotations

import gzip
import io
import json
import datetime as dt
import os
import subprocess
import urllib.error
import urllib.parse
import sys
import tempfile
import unittest
import zipfile
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import reuse_policy_replay as rpr  # noqa: E402
import reuse_replay_collect as rrc
from spawn_closure import SpawnIndex  # noqa: E402

SCENARIOS = HERE / "fixtures" / "reuse_policy_replay"
TOOL = HERE / "reuse_policy_replay.py"

DESIGN_SCENARIOS = {
    "env-read selftest", "generated-list drift", "host-shaped gate", "masked verdict",
    "flake on one VM", "base-red poison", "iOS PostBuild crash", "unpinned tool", "stale build dir",
    "affected-selection misses", "binary identity manifest",
}


def group(**kw) -> dict:
    run = {"run_id": "g1", "run_kind": "merge_group", "pr": 1, "head_sha": "h1", "group_sha": "m1",
           "checkout_sha": "m1", "checkout_parents": ["b2", "h1"], "base_sha": "b2", "merge_tree": "t2",
           "runner_image": None, "created_at": "2026-09-29T12:00:00Z",
           "ctest": {"ran": True, "complete": True, "failed": 0}, "build_failed": False, "observed_decision": None}
    run.update(kw)
    return run


def head(**kw) -> dict:
    run = {"run_id": "p1", "run_kind": "pr_head", "pr": 1, "head_sha": "h1", "group_sha": None,
           "checkout_sha": "r1", "checkout_parents": ["b1", "h1"], "base_sha": "b1", "merge_tree": "t1",
           "runner_image": None, "created_at": "2026-09-29T11:00:00Z",
           "ctest": {"complete": True, "full_suite": True, "failed": 0}, "receipt_issued": True,
           "required_contexts_green": True}
    run.update(kw)
    return run


def pair(drift=("docs/guides/versioning.md",), stacked=False) -> dict:
    return {"pr": 1, "head_sha": "h1", "group_run_id": "g1", "stacked": stacked,
            "heads": [{"run_id": "p1", "drift_files": list(drift), "drift_declared_input_hits": [],
                       "required_contexts_green": True}]}


def t(test_id: str, outcome: str = "pass", attempts: int = 1, dur: float = 10.0, **kw) -> dict:
    return {"test_id": test_id, "outcome": outcome, "attempts": attempts, "duration_s": dur, **kw}


def corpus(tests: list[dict], **pair_kw) -> rpr.Corpus:
    return rpr.Corpus([group(), head()], [pair(**pair_kw)], tests={"g1": tests})


class CutoffTests(unittest.TestCase):
    FIX = "f1x"

    @staticmethod
    def corpus(checkouts):
        runs = [group(run_id=f"g{i}", checkout_sha=sha, created_at=f"2026-10-0{i}T12:00:00Z")
                for i, sha in enumerate(checkouts, start=1)]
        return rpr.Corpus(runs + [head()], [])

    def contains(self, after_fix):
        return lambda commit, checkout: after_fix.get(checkout)

    def test_the_cutoff_is_the_first_group_containing_the_fix(self):
        c = self.corpus(["a", "b", "c", "d"])
        cut = rpr.cutoff_after(c, self.FIX, self.contains({"a": False, "b": True, "c": True, "d": True}))
        self.assertEqual((cut["since"], cut["group_run_id"], cut["groups_after"]),
                         ("2026-10-02T12:00:00Z", "g2", 3))

    def test_a_later_group_without_the_fix_leaves_no_time_window(self):
        c = self.corpus(["a", "b", "c"])
        with self.assertRaisesRegex(rpr.CutoffUnproven, "do not contain it.*g3"):
            rpr.cutoff_after(c, self.FIX, self.contains({"a": False, "b": True, "c": False}))

    def test_an_unknown_answer_is_not_a_no(self):
        c = self.corpus(["a", "b"])
        with self.assertRaisesRegex(rpr.CutoffUnproven, "cannot tell.*g1"):
            rpr.cutoff_after(c, self.FIX, self.contains({"a": None, "b": True}))
        with self.assertRaisesRegex(rpr.CutoffUnproven, "no merge group"):
            rpr.cutoff_after(c, self.FIX, self.contains({"a": False, "b": False}))

    def test_the_cli_derives_since_from_the_commit(self):
        with tempfile.TemporaryDirectory() as tmp:
            corpus = Path(tmp) / "c"
            rpr.write_jsonl(corpus / "runs.jsonl", [group(run_id="g1", checkout_sha="old", created_at="2026-10-01T12:00:00Z"),
                                                     group(run_id="g2", checkout_sha="new", created_at="2026-10-05T12:00:00Z"),
                                                     head()])
            rpr.write_jsonl(corpus / "pairs.jsonl", [KeyBlindTests.pair(1, ["test/old-miss"]) | {"group_run_id": "g1"},
                                                     KeyBlindTests.pair(2, []) | {"group_run_id": "g2"}])
            listed = Path(tmp) / "list.json"
            listed.write_text(json.dumps({"schema": rpr.KEY_BLIND_SCHEMA, "executables": {}}), encoding="utf-8")
            argv = ["key-blind", "--corpus", str(corpus), "--list", str(listed)]
            answers = {"old": False, "new": True}
            with mock.patch.object(rrc, "ancestry", return_value=lambda commit, checkout: answers[checkout]), \
                    mock.patch("sys.stdout", new_callable=io.StringIO) as out:
                self.assertEqual(rpr.main(argv + ["--since-commit", self.FIX]), 0)
            self.assertIn("since 2026-10-05T12:00:00Z: first group containing f1x is run g2", out.getvalue())
            answers["new"] = None
            with mock.patch.object(rrc, "ancestry", return_value=lambda commit, checkout: answers[checkout]), \
                    mock.patch("sys.stderr", new_callable=io.StringIO) as err:
                self.assertEqual(rpr.main(argv + ["--since-commit", self.FIX]), 2)
            self.assertIn("CUTOFF UNPROVEN", err.getvalue())
            answers["new"] = True
            with mock.patch.object(rrc, "ancestry", return_value=lambda commit, checkout: answers[checkout]), \
                    mock.patch("sys.stderr", new_callable=io.StringIO) as err:
                self.assertEqual(rpr.main(argv + ["--since-commit", self.FIX, "--since", "2026-10-01"]), 2)
            self.assertIn("exclusive", err.getvalue())


class SameBytesTests(unittest.TestCase):
    T = "a test"

    def run_with(self, digests, outcomes):
        """digests: run -> sha of the test's executable (None: no record);
        outcomes: run -> the test's outcome in that run's rows."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            runs = [group(run_id="g1", created_at="2026-10-05T12:00:00Z"), head(run_id="p1")]
            runs += [head(run_id=r, created_at=f"2026-10-0{i}T00:00:00Z") for i, r in enumerate(("w1", "w2"), 1)]
            for run_id, outcome in outcomes.items():
                rpr.write_jsonl(root / "tests" / f"{run_id}.jsonl.gz", [t("other"), t(self.T, outcome)])
            corpus = rpr.Corpus(runs, [dict(pair(), source_key_head_run_id="p1")])
            records = {r: None if d is None else {"executables": {self.T: "test/x"}, "binaries": {"test/x": d}}
                       for r, d in digests.items()}
            row = {"pr": 1, "group_run_id": "g1", "test_id": self.T, "outcome": "fail", "attempts": 2, "reason": "r"}
            with mock.patch.object(rrc.Collector, "reuse_record", lambda self, run_id: records.get(run_id)):
                (out,) = rrc.same_bytes_evidence(root, corpus, [row])
            return out

    def test_identical_bytes_and_a_third_run_passing_on_them_qualifies(self):
        out = self.run_with({"p1": "aa", "g1": "aa", "w1": "bb", "w2": "aa"},
                            {"p1": "pass", "g1": "fail", "w1": "pass", "w2": "pass"})
        self.assertEqual((out["qualifies"], out["witness_run_id"]), (True, "w2"))   # w1 passed on other bytes

    def test_bytes_that_moved_do_not_qualify(self):
        out = self.run_with({"p1": "aa", "g1": "cc", "w1": "cc"}, {"p1": "pass", "g1": "fail", "w1": "pass"})
        self.assertEqual((out["qualifies"], out["witness_run_id"]), (False, None))

    def test_the_head_pass_alone_is_not_a_witness(self):
        out = self.run_with({"p1": "aa", "g1": "aa", "w1": "aa"}, {"p1": "pass", "g1": "fail", "w1": "fail"})
        self.assertEqual(out["qualifies"], False)

    def test_a_missing_record_is_no_evidence(self):
        out = self.run_with({"p1": None, "g1": "aa", "w1": "aa"}, {"p1": "pass", "g1": "fail", "w1": "pass"})
        self.assertEqual((out["head_digest"], out["qualifies"]), (None, False))

    def test_score_reports_the_line_and_still_fails_on_every_false_skip(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "c"
            rpr.write_jsonl(root / "runs.jsonl", [group(), head()])
            rpr.write_jsonl(root / "pairs.jsonl", [pair()])
            rpr.write_jsonl(root / "tests" / "g1.jsonl.gz", [t("skills-doc-sync", "fail", 2), t("other")])
            evidence = lambda corpus_dir, corpus, rows, gh=None: [dict(r, head_run_id="p1", head_digest="aa",
                                                                         group_digest="aa", witness_run_id="w",
                                                                         qualifies=True) for r in rows]
            argv = ["score", "--corpus", str(root), "--policy", "inert-drift"]
            with mock.patch.object(rrc, "same_bytes_evidence", evidence), \
                    mock.patch("sys.stdout", new_callable=io.StringIO) as out:
                self.assertEqual(rpr.main(argv + ["--same-bytes"]), 1)
            self.assertIn("same-bytes nondeterministic 1 of 1 false skips (net 0)", out.getvalue())
            self.assertIn("witness w", out.getvalue())
            with mock.patch("sys.stdout", new_callable=io.StringIO) as out:
                self.assertEqual(rpr.main(argv), 1)
            self.assertNotIn("same-bytes", out.getvalue())


class Stage0Tests(unittest.TestCase):
    W = ["pulp-test-a", "pulp-test-b"]

    @staticmethod
    def v2(group_run, head_run, unreached=(), rebuilt=(), scanned=False):
        return {"pr": int(group_run[1:]), "group_run_id": group_run, "source_key_head_run_id": head_run,
                "source_key": {"content_keyed": True, "cmake-codemodel-recorded": {
                    "unreached_changed_binaries": [f"test/{u}" for u in unreached],
                    "rebuilt": [f"test/{r}" for r in rebuilt], "data_scanned": scanned}}}

    @staticmethod
    def rec(binaries, bound=()):
        return {"link": {f"test/{n}": {} for n in binaries}, "binaries": {f"test/{n}": d for n, d in binaries.items()},
                "declared_commit_bound": [f"test/{b}" for b in bound]}

    def stage0(self, pairs, records, checkouts, inside, lists):
        runs = [group(run_id=g, checkout_sha=sha, created_at=f"2026-10-0{i}T12:00:00Z")
                for i, (g, sha) in enumerate(checkouts.items(), start=1)]
        corpus = rpr.Corpus(runs, pairs)
        with mock.patch.object(rrc.Collector, "reuse_record", lambda self, run_id: records.get(run_id)), \
                mock.patch.object(rrc, "key_blind_list_at", lambda collector, sha: lists.get(sha)):
            return rrc.stage0_pairs(Path("/nonexistent"), corpus, "fix", self.W,
                                    lambda fix, sha: inside.get(sha))

    def test_each_watched_executable_is_classified_once(self):
        records = {"h1": self.rec({"pulp-test-a": "x", "pulp-test-b": "y"}),
                   "g1": self.rec({"pulp-test-a": "x", "pulp-test-b": "z"}, bound=["pulp-test-a"]),
                   "h2": self.rec({"pulp-test-a": "x", "pulp-test-b": "y"}),
                   "g2": self.rec({"pulp-test-a": "q", "pulp-test-b": "y"}),
                   "h3": self.rec({"pulp-test-a": "x"}), "g3": self.rec({"pulp-test-a": "x", "pulp-test-b": "y"})}
        out = self.stage0([self.v2("g1", "h1", rebuilt=["pulp-test-b"]),
                           self.v2("g2", "h2", unreached=["pulp-test-a", "pulp-test-c"]),
                           self.v2("g3", "h3"),
                           self.v2("g4", "h4"), self.v2("g5", "h5"),
                           dict(self.v2("g6", "h6"), source_key={"content_keyed": False})],
                          records, {"g1": "s1", "g2": "s2", "g3": "s3", "g4": "s4", "g5": "s5", "g6": "s6"},
                          {"s1": True, "s2": True, "s3": True, "s4": False, "s5": None, "s6": True},
                          {"s1": {"pulp-test-a"}, "s2": set(), "s3": None})
        rows = {r["group_run_id"]: r for r in out["pairs"]}
        self.assertEqual(sorted(rows), ["g1", "g2", "g3"])           # g4 lacks the fix, g6 is not content-keyed
        self.assertEqual(out["ancestry_unknown"], ["g5"])
        self.assertEqual((rows["g1"]["relinked_identical"], rows["g1"]["rebuilt"], rows["g1"]["commit_bound"],
                          rows["g1"]["key_blind"], rows["g1"]["relinked_clean"]),
                         (["pulp-test-a"], ["pulp-test-b"], 1, 1, False))
        self.assertEqual((rows["g2"]["regression"], rows["g2"]["relinked_identical"], rows["g2"]["unreached_outside"],
                          rows["g2"]["key_blind"]), (["pulp-test-a"], ["pulp-test-b"], ["pulp-test-c"], 0))
        self.assertEqual((rows["g3"]["missing"], rows["g3"]["key_blind"]), (["pulp-test-b"], None))

    def test_a_pair_with_both_relinked_identically_is_relinked_clean(self):
        records = {"h1": self.rec({"pulp-test-a": "x", "pulp-test-b": "y"}),
                   "g1": self.rec({"pulp-test-a": "x", "pulp-test-b": "y"})}
        (row,) = self.stage0([self.v2("g1", "h1")], records, {"g1": "s1"}, {"s1": True}, {"s1": set()})["pairs"]
        self.assertTrue(row["relinked_clean"])
        # Equal bytes the key still reports unreached are not evidence of a
        # clean relink: the record and the key disagree.
        (row,) = self.stage0([self.v2("g1", "h1", unreached=["pulp-test-a"])], records, {"g1": "s1"},
                             {"s1": True}, {"s1": set()})["pairs"]
        self.assertEqual((row["relinked_clean"], row["missing"]), (False, ["pulp-test-a"]))

    def test_the_trailing_clean_run_ends_at_the_newest_pair(self):
        rows = [{"pr": i, "group_run_id": f"g{i}", "unreached": u} for i, u in enumerate([[], ["x"], [], [], []])]
        self.assertEqual(rrc.trailing_clean(rows, "g0", set()),
                         {"count": 3, "restart_found": True, "broken_by": {"pr": 1, "group_run_id": "g1"}})
        self.assertEqual(rrc.trailing_clean(rows, "g2", set())["count"], 3)     # counted from the restart
        self.assertEqual(rrc.trailing_clean(rows, "g2", {"g4"})["count"], 0)     # a false skip breaks it
        self.assertEqual(rrc.trailing_clean(rows, "g9", set())["restart_found"], False)
        all_clean = [dict(r, unreached=[]) for r in rows]
        self.assertEqual(rrc.trailing_clean(all_clean, "g2", set())["count"], 3)   # never past the restart

    def test_the_detected_reader_control_reads_every_list_and_its_negative_control(self):
        declared = lambda n, seen: {f"e{i}": {"data": "declared", "detected_sources": ["s"] if i < seen else []}
                                    for i in range(n)}
        docs = {"s1": {"executables_scanned_for": ["data"], "executables": declared(20, 20)},
                "s2": {"executables_scanned_for": ["data"], "executables": {"e": {"data": "declared"}}},
                "s3": {"executables_scanned_for": ["data"], "executables": declared(30, 10)},
                "s4": {"executables_scanned_for": ["spawns"], "executables": {}}, "s5": None}
        runs = [group(run_id=g, checkout_sha=sha) for g, sha in
                (("g1", "s1"), ("g2", "s2"), ("g3", "s3"), ("g4", "s4"), ("g5", "s5"))]
        pairs = [self.v2("g1", None, scanned=True), self.v2("g2", None, scanned=True), self.v2("g3", None),
                 self.v2("g4", None), self.v2("g5", None)]
        with mock.patch.object(rrc.Collector, "script_inputs_at", lambda self, sha: docs.get(sha)):
            out = rrc.data_scan_control(Path("/nonexistent"), rpr.Corpus(runs, pairs))
        self.assertEqual((out["lists"], out["declaring"], out["holds"], out["no_data_scan"], out["unreadable"]),
                         (5, 3, 1, 1, 1))
        self.assertEqual(out["fails"], {"detected_sources absent": 1, "below the detected-reader threshold": 1})
        self.assertEqual((out["pairs_on_failing_list"], out["read_as_scanned_on_failing_list"]), (2, 1))

    def test_a_missing_commit_is_not_a_tree_without_the_list(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "r"
            git = ["git", "-C", str(repo), "-c", "user.name=t", "-c", "user.email=t@t", "-c", "commit.gpgsign=false"]
            subprocess.run(["git", "init", "-q", str(repo)], check=True)
            (repo / "README").write_text("x", encoding="utf-8")
            subprocess.run(git + ["add", "README"], check=True)
            subprocess.run(git + ["commit", "-q", "-m", "a"], check=True)
            before = subprocess.run(git + ["rev-parse", "HEAD"], capture_output=True, text=True, encoding="utf-8").stdout.strip()
            (repo / "tools" / "ci").mkdir(parents=True)
            (repo / rrc.KEY_BLIND_LIST_PATH).write_text(json.dumps({"schema": rpr.KEY_BLIND_SCHEMA, "executables": {
                "test/pulp-test-a": {}}}), encoding="utf-8")
            subprocess.run(git + ["add", rrc.KEY_BLIND_LIST_PATH], check=True)
            subprocess.run(git + ["commit", "-q", "-m", "b"], check=True)
            after = subprocess.run(git + ["rev-parse", "HEAD"], capture_output=True, text=True, encoding="utf-8").stdout.strip()
            c = rrc.Collector.__new__(rrc.Collector)
            c.repo, c.cache, c.gh = repo, Path(tmp) / "cache", None
            self.assertEqual(rrc.key_blind_list_at(c, before), set())
            self.assertEqual(rrc.key_blind_list_at(c, after), {"pulp-test-a"})
            self.assertIsNone(rrc.key_blind_list_at(c, "0" * 40))   # git says "not in"; the commit is not here

    def test_the_cli_reads_the_control_again_over_the_window_pairs_only(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "c"
            rpr.write_jsonl(root / "runs.jsonl", [group(run_id="g1"), group(run_id="g2"), head()])
            rpr.write_jsonl(root / "pairs.jsonl", [dict(pair(), group_run_id="g1"), dict(pair(), group_run_id="g2")])
            seen = []
            control = {"lists": 1, "declaring": 1, "holds": 1, "fails": {}, "no_data_scan": 0, "unreadable": 0,
                       "pairs_on_failing_list": 0, "read_as_scanned_on_failing_list": 0}

            def record(corpus_dir, corpus, repo, gh):
                seen.append(sorted(p["group_run_id"] for p in corpus.pairs))
                return control
            row = {"pr": 1, "group_run_id": "g2", "unreached": [], "regression": [], "key_blind": 0, "commit_bound": 0,
                   "relinked_clean": True, "rebuilt": [], "unreached_outside": []}
            with mock.patch.object(rrc, "GitHub"), mock.patch.object(rrc, "ancestry"), \
                    mock.patch.object(rrc, "stage0_pairs", return_value={"pairs": [row], "ancestry_unknown": []}), \
                    mock.patch.object(rrc, "data_scan_control", record), \
                    mock.patch("sys.stdout", new_callable=io.StringIO):
                self.assertEqual(rpr.main(["stage0", "--corpus", str(root), "--fix", "f", "--restart-run", "g2",
                                           "--watch", "pulp-test-a"]), 0)
            self.assertEqual(seen, [["g1", "g2"], ["g2"]])

    def test_the_cli_exit_codes(self):
        base = {"pairs": [], "ancestry_unknown": []}
        clean = {"count": 3, "restart_found": True, "broken_by": None}
        control = {"lists": 1, "declaring": 1, "holds": 1, "fails": {}, "no_data_scan": 0, "unreadable": 0,
                   "pairs_on_failing_list": 0, "read_as_scanned_on_failing_list": 0}
        regression = {"pr": 1, "group_run_id": "g1", "regression": ["pulp-test-a"], "key_blind": 0,
                      "commit_bound": 0, "relinked_clean": False, "rebuilt": [], "unreached_outside": []}
        cases = [(base, clean, control, 0), (dict(base, ancestry_unknown=["g1"]), clean, control, 2),
                 (base, dict(clean, restart_found=False), control, 2), (dict(base, pairs=[regression]), clean, control, 1),
                 (base, clean, dict(control, read_as_scanned_on_failing_list=1), 1)]
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "c"
            rpr.write_jsonl(root / "runs.jsonl", [group(), head()])
            rpr.write_jsonl(root / "pairs.jsonl", [pair()])
            for st, run, dc, code in cases:
                with mock.patch.object(rrc, "GitHub"), mock.patch.object(rrc, "ancestry"), \
                        mock.patch.object(rrc, "stage0_pairs", return_value=st), \
                        mock.patch.object(rrc, "trailing_clean", return_value=run), \
                        mock.patch.object(rrc, "data_scan_control", return_value=dc), \
                        mock.patch("sys.stdout", new_callable=io.StringIO) as out:
                    self.assertEqual(rpr.main(["stage0", "--corpus", str(root), "--fix", "f", "--watch", "pulp-test-a"]),
                                     code, (st, run, dc))
                self.assertIn("(c) detected-reader control", out.getvalue())
                self.assertIn("(c) within the (b) window", out.getvalue())


class KeyBlindTests(unittest.TestCase):
    @staticmethod
    def pair(pr, unreached, content_keyed=True):
        return {"pr": pr, "group_run_id": f"g{pr}", "source_key": {
            "content_keyed": content_keyed,
            "cmake-codemodel-recorded": {"unreached_changed_binaries": list(unreached)}}}

    def test_the_list_grows_from_content_keyed_misses_only(self):
        doc, added = rpr.key_blind_update([self.pair(1, ["test/a"]), self.pair(2, ["test/b"], content_keyed=False),
                                           self.pair(3, ["test/a", "test/c"])], None)
        self.assertEqual(added, ["test/a", "test/c"])
        self.assertEqual(doc["executables"]["test/a"]["example"], {"pr": 1, "group_run_id": "g1"})
        self.assertNotIn("test/b", doc["executables"])          # v1 records: the blunt rules still apply there

    def test_the_list_never_shrinks_and_keeps_its_explanations(self):
        existing = {"schema": rpr.KEY_BLIND_SCHEMA, "executables": {
            "test/old": {"example": {"pr": 9, "group_run_id": "g9"}, "explained": "linker stub order"}}}
        doc, added = rpr.key_blind_update([self.pair(4, [])], existing)
        self.assertEqual(added, [])
        self.assertEqual(doc["executables"]["test/old"]["explained"], "linker stub order")
        with self.assertRaises(ValueError):
            rpr.key_blind_update([], {"schema": "other"})

    def test_a_delisted_name_re_enters_when_a_content_keyed_pair_shows_it_unreached(self):
        # Delisting is a reviewed edit of the list, not a property of the
        # update: a name taken off comes back the first time the key misses
        # it again, with the miss that brought it back as its example.
        existing = {"schema": rpr.KEY_BLIND_SCHEMA, "executables": {
            "test/kept": {"example": {"pr": 1, "group_run_id": "g1"}, "explained": "linker stub order"}}}
        doc, added = rpr.key_blind_update([self.pair(5, [])], existing)
        self.assertEqual((added, sorted(doc["executables"])), ([], ["test/kept"]))
        doc, added = rpr.key_blind_update([self.pair(6, ["test/delisted"], content_keyed=False),
                                           self.pair(7, ["test/delisted"])], existing)
        self.assertEqual(added, ["test/delisted"])
        self.assertEqual(doc["executables"]["test/delisted"],
                         {"example": {"pr": 7, "group_run_id": "g7"}, "explained": None})
        self.assertEqual(doc["executables"]["test/kept"]["explained"], "linker stub order")

    def test_the_objc_stub_executables_are_off_the_checked_in_list_and_can_return(self):
        # The five linked deterministically once -Wl,-objc_stubs_small was
        # passed, so the checked-in list no longer carries them; a key miss
        # on any of them lists it again.
        checked_in = json.loads((rpr.REPO_ROOT / "tools" / "ci" / "key_blind_executables.json").read_text(encoding="utf-8"))
        stubs = ["test/pulp-test-group-core-standalone", "test/pulp-test-settings-sections",
                 "test/pulp-test-standalone-recording", "test/pulp-test-standalone-rt",
                 "test/pulp-test-timeline-phase1-examples"]
        self.assertEqual(sorted(set(stubs) & set(checked_in["executables"])), [])
        doc, added = rpr.key_blind_update([self.pair(8, stubs)], checked_in)
        self.assertEqual(added, stubs)
        self.assertLessEqual(set(checked_in["executables"]), set(doc["executables"]))

    def test_since_keeps_misses_older_than_a_delisting_out_of_the_list(self):
        with tempfile.TemporaryDirectory() as tmp:
            corpus = Path(tmp) / "c"
            rpr.write_jsonl(corpus / "runs.jsonl", [group(run_id="g1", created_at="2026-10-01T12:00:00Z"),
                                                     group(run_id="g2", created_at="2026-10-05T12:00:00Z"),
                                                     group(run_id="g4", created_at="2026-10-03T00:00:00Z"),
                                                     head()])
            rpr.write_jsonl(corpus / "pairs.jsonl", [
                self.pair(1, ["test/delisted"]) | {"group_run_id": "g1"},
                self.pair(2, []) | {"group_run_id": "g2"},
                self.pair(3, ["test/unknown-group"]) | {"group_run_id": "g9"},
                self.pair(4, ["test/at-cutoff"]) | {"group_run_id": "g4"}])
            listed = Path(tmp) / "list.json"
            listed.write_text(json.dumps({"schema": rpr.KEY_BLIND_SCHEMA, "executables": {}}), encoding="utf-8")
            argv = ["key-blind", "--corpus", str(corpus), "--list", str(listed)]
            self.assertEqual(rpr.main(argv + ["--since", "2026-10-04T00:00:00Z"]), 0)
            self.assertEqual(rpr.main(argv + ["--since", "2026-10-04"]), 0)
            self.assertEqual(rpr.main(argv + ["--since", "2026-10-01"]), 1)   # the old miss is inside
            self.assertEqual(rpr.main(argv + ["--since", "2026-10-03T00:00:00Z"]), 1)  # a group at the cutoff is inside
            self.assertEqual(rpr.main(argv), 1)

    def test_the_cli_fails_on_a_new_entry_unless_written(self):
        with tempfile.TemporaryDirectory() as tmp:
            corpus = Path(tmp) / "c"
            rpr.write_jsonl(corpus / "runs.jsonl", [group(), head()])
            rpr.write_jsonl(corpus / "pairs.jsonl", [dict(pair(), source_key={
                "content_keyed": True, "cmake-codemodel-recorded": {"unreached_changed_binaries": ["test/x"]}})])
            listed = Path(tmp) / "list.json"
            argv = ["key-blind", "--corpus", str(corpus), "--list", str(listed)]
            self.assertEqual(rpr.main(argv), 1)
            self.assertFalse(listed.exists())
            self.assertEqual(rpr.main(argv + ["--write"]), 0)
            self.assertIn("test/x", json.loads(listed.read_text(encoding="utf-8"))["executables"])
            self.assertEqual(rpr.main(argv), 0)                 # nothing new the second time


class ScenarioTests(unittest.TestCase):
    def test_every_scenario_scores_its_stated_verdict(self):
        results = rpr.run_scenarios(SCENARIOS)
        bad = [r for r in results if not r["ok"]]
        self.assertEqual(bad, [], "scenario verdicts differ from the fixtures")
        self.assertGreaterEqual(len(results), 20)

    def test_all_design_scenarios_are_present(self):
        names = {r["scenario"] for r in rpr.run_scenarios(SCENARIOS)}
        self.assertEqual(DESIGN_SCENARIOS - names, set())

    def test_cli_scenarios_exit_zero(self):
        proc = subprocess.run([sys.executable, str(TOOL), "score", "--scenarios", str(SCENARIOS)],
                              capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertNotIn("FAIL", proc.stdout)

    def test_a_wrong_expectation_is_reported(self):
        with tempfile.TemporaryDirectory() as tmp:
            doc = json.loads((SCENARIOS / "inert_drift_rules.json").read_text(encoding="utf-8"))
            doc["cases"] = doc["cases"][:1]
            doc["cases"][0]["expect"]["false_skips"] = 0  # the truth is 1
            (Path(tmp) / "x.json").write_text(json.dumps(doc), encoding="utf-8")
            results = rpr.run_scenarios(Path(tmp))
            self.assertFalse(results[0]["ok"])
            self.assertEqual(results[0]["mismatches"]["false_skips"], {"expected": 0, "actual": 1})


class ScoreTests(unittest.TestCase):
    def test_inert_drift_skipping_a_real_failure_is_a_false_skip(self):
        result = rpr.score(corpus([t("skills-doc-sync", "fail", 2), t("other")]), "inert-drift")
        self.assertEqual(result["skipped_groups"], 1)
        self.assertEqual(result["false_skips"], 1)
        self.assertEqual(result["false_skip_rows"][0]["test_id"], "skills-doc-sync")
        self.assertEqual(result["flake_skips"], 0)
        self.assertEqual(result["verdict"], "UNSAFE: false skips")

    def test_the_report_states_how_many_failures_the_window_could_catch(self):
        result = rpr.score(corpus([t("a", "fail", 2), t("b", "timeout"), t("c"), t("d", "pass", 2)]), "none")
        self.assertEqual(result["failing_group_tests"], 2)   # a flake that passed on retry is not one
        self.assertIn("held 2 failing tests", rpr.render(result))
        self.assertIn("cannot see data reads", rpr.render(result))

    def test_a_run_stopped_on_a_failure_is_scored(self):
        stopped = rpr.Corpus([group(ctest={"ran": True, "complete": False, "failed": 1}), head()], [pair()],
                             tests={"g1": [t("a", "fail", 2)]})
        self.assertEqual(rpr.score(stopped, "inert-drift")["false_skips"], 1)
        cut = rpr.Corpus([group(ctest={"ran": True, "complete": False, "failed": 0}), head()], [pair()],
                         tests={"g1": [t("a")]})
        self.assertEqual(rpr.score(cut, "inert-drift")["statuses"], {"incomplete": 1})

    def test_timeout_is_a_failure(self):
        result = rpr.score(corpus([t("slow-one", "timeout", 2)]), "inert-drift")
        self.assertEqual(result["false_skips"], 1)

    def test_fail_then_pass_is_a_flake_skip_not_a_false_skip(self):
        result = rpr.score(corpus([t("WorkerPool", "pass", 2), t("other")]), "inert-drift")
        self.assertEqual(result["flake_skips"], 1)
        self.assertEqual(result["false_skips"], 0)

    def test_exonerated_failure_is_a_flake_skip(self):
        result = rpr.score(corpus([t("x", "fail", 2, exonerated=True)]), "inert-drift")
        self.assertEqual((result["flake_skips"], result["false_skips"]), (1, 0))

    def test_passing_skipped_group_reads_full_benefit(self):
        result = rpr.score(corpus([t("a", dur=5.0), t("b", dur=15.0)]), "inert-drift", {"min_sample": 1})
        self.assertEqual(result["benefit_median"], 1.0)
        self.assertEqual(result["skipped_test_seconds"], 20.0)
        self.assertEqual(result["verdict"], "safe over the window")

    def test_quartiles_come_from_the_per_group_shares(self):
        groups = [group(run_id=f"g{i}", group_sha=f"m{i}", checkout_sha=f"m{i}") for i in range(4)]
        pairs = [dict(pair(), group_run_id=f"g{i}") for i in range(4)]
        tests = {f"g{i}": [t("a", dur=1.0), t("b", dur=1.0)] for i in range(4)}
        pairs[0]["heads"][0]["drift_files"] = ["core/x.cpp"]  # runs: share 0
        result = rpr.score(rpr.Corpus(groups + [head()], pairs, tests=tests), "inert-drift")
        self.assertEqual((result["benefit_p25"], result["benefit_median"], result["benefit_p75"]), (1.0, 1.0, 1.0))
        self.assertEqual(result["group_test_seconds"], 8.0)
        pairs[1]["heads"][0]["drift_files"] = ["core/x.cpp"]
        result = rpr.score(rpr.Corpus(groups + [head()], pairs, tests=tests), "inert-drift")
        self.assertEqual((result["benefit_p25"], result["benefit_median"], result["benefit_p75"]), (0.0, 0.5, 1.0))

    def test_skip_nothing_control_reads_zero(self):
        result = rpr.score(corpus([t("a", "fail", 2)]), "none")
        self.assertEqual((result["benefit_median"], result["false_skips"]), (0.0, 0))

    def test_failure_in_a_group_the_policy_runs_is_not_a_false_skip(self):
        result = rpr.score(corpus([t("a", "fail", 2)], drift=("core/view/src/widgets.cpp",)), "inert-drift")
        self.assertEqual((result["skipped_groups"], result["false_skips"]), (0, 0))

    def test_missing_data_runs_everything_and_lowers_coverage(self):
        c = corpus([t("a", "fail", 2)], stacked=None)
        result = rpr.score(c, "inert-drift")
        self.assertEqual((result["evaluable_pairs"], result["coverage"], result["false_skips"]), (0, 0.0, 0))

    def test_whole_receipt_needs_exact_base_and_tree(self):
        result = rpr.score(corpus([t("a")]), "whole-receipt")
        self.assertEqual(result["skipped_groups"], 0)
        exact = rpr.Corpus([group(base_sha="b1", checkout_parents=["b1", "h1"], merge_tree="t1"), head()],
                           [pair(drift=())], tests={"g1": [t("a")]})
        self.assertEqual(rpr.score(exact, "whole-receipt")["skipped_groups"], 1)

    def test_head_without_green_full_suite_is_not_a_receipt(self):
        for override in ({"ctest": {"complete": True, "full_suite": False, "failed": 0}},
                         {"ctest": {"complete": True, "full_suite": True, "failed": 1}},
                         {"ctest": {"complete": False, "full_suite": True, "failed": 0}}):
            c = rpr.Corpus([group(), head(**override)], [pair()], tests={"g1": [t("a", "fail", 2)]})
            result = rpr.score(c, "inert-drift")
            self.assertEqual((result["skipped_groups"], result["evaluable_pairs"]), (0, 0), override)

    def test_observed_decisions_are_compared(self):
        c = rpr.Corpus([group(observed_decision="refuse"), head()], [pair()], tests={"g1": [t("a")]})
        self.assertEqual(rpr.score(c, "inert-drift")["replay_vs_observed"]["replay_only"], 1)

    def test_seams_refuse_to_score(self):
        for name in ("suite-source-key", "per-executable"):
            with self.assertRaises(rpr.PolicyNotImplemented):
                rpr.score(corpus([t("a")]), name)

    def test_cli_score_exits_one_on_a_false_skip(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rpr.write_jsonl(root / "runs.jsonl", [group(), head()])
            rpr.write_jsonl(root / "pairs.jsonl", [pair()])
            rpr.write_jsonl(root / "tests" / "g1.jsonl.gz", [t("a", "fail", 2)])
            proc = subprocess.run([sys.executable, str(TOOL), "score", "--corpus", tmp, "--policy", "inert-drift"],
                                  capture_output=True, text=True, encoding="utf-8")
            self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
            self.assertIn("FALSE SKIPS 1", proc.stdout)
            rpr.write_jsonl(root / "tests" / "g1.jsonl.gz", [t("a")])
            proc = subprocess.run([sys.executable, str(TOOL), "score", "--corpus", tmp, "--policy", "inert-drift"],
                                  capture_output=True, text=True, encoding="utf-8")
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)


class EntryDeltaAttributionUnitTests(unittest.TestCase):
    """Rule-level checks that do not depend on replay corpus fixtures."""

    def test_docs_caused_reasons_fail_closed(self):
        group = {"first_parent_delta_files": ["docs/a.md"], "delta_cmake_named": [],
                 "entry_test_facts": {"t": {"kind": "compiled", "deterministic": False, "declared_inputs": None,
                                            "executable": "test/x", "sources_naming_delta": []}}}
        self.assertIsNone(rpr.docs_caused(group, "t"))
        for change, reason in (
                ({"first_parent_delta_files": ["docs/migrations/v.md"]}, "FORCE_BUILD"),
                ({"delta_cmake_named": None}, "not scanned"),
                ({"delta_cmake_named": ["tools/cli/CMakeLists.txt"]}, "non-test CMake"),
                ({"entry_test_facts": {}}, "no facts"),
                ({"entry_test_facts": {"t": {"kind": "compiled", "deterministic": None}}}, "tier unknown"),
                ({"entry_test_facts": {"t": {"kind": "compiled", "deterministic": False}}}, "executable unknown"),
                ({"entry_test_facts": {"t": {"kind": "compiled", "deterministic": False, "executable": "x",
                                             "sources_naming_delta": None}}}, "sources unknown"),
                ({"entry_test_facts": {"t": {"kind": "compiled", "deterministic": False, "executable": "x",
                                             "sources_naming_delta": ["test/t.cpp"]}}}, "names a delta"),
                ({"entry_test_facts": {"t": {"kind": "compiled", "deterministic": False, "executable": "x",
                                             "declared_inputs": ["docs"], "sources_naming_delta": []}}},
                 "data inputs"),
                ({"entry_test_facts": {"t": {"kind": "script", "deterministic": False}}}, "without a declared"),
                ({"entry_test_facts": {"t": {"kind": "unknown", "deterministic": False}}}, "kind unknown")):
            self.assertIn(reason, rpr.docs_caused(dict(group, **change), "t"), change)

    def test_quarantine_candidates_need_three_docs_groups(self):
        rows = []
        corpus_runs = []
        for i in range(3):
            corpus_runs.append({"run_id": f"g{i}", "run_kind": "merge_group", "macos_conclusion": "failure",
                                "first_parent_delta_files": ["docs/a.md"], "delta_cmake_named": [],
                                "entry_test_facts": {"t": {"kind": "script", "deterministic": False,
                                                           "declared_inputs": ["tools/x.py"]}},
                                "head_sha": "h", "pr_merge": {"merged_at": "x", "merge_commit_sha": f"m{i}",
                                                              "head_sha": "h"},
                                "landing_group_run_id": f"l{i}", "landing_contains_merge": True,
                                "main_push_run": {"conclusion": "success"}, "created_at": "2026-11-01T10:00:00Z"})
            corpus_runs.append({"run_id": f"l{i}", "run_kind": "merge_group", "group_sha": f"m{i}",
                                "macos_conclusion": "success", "landed": True})
            rows.append({"pr": i, "group_run_id": f"g{i}", "test_id": "t"})
        result = rpr.attribute_failures(rpr.Corpus(corpus_runs, []), rows, 3)
        self.assertEqual((result["exonerated"], result["quarantine_candidates"]), (3, ["t"]))
        result = rpr.attribute_failures(rpr.Corpus(corpus_runs, []), rows[:2], 3)
        self.assertEqual(result["quarantine_candidates"], [])


class EntryDeltaCollectTests(unittest.TestCase):
    def collector(self, doc=None, local=False, error=None) -> rrc.Collector:
        c = rrc.Collector.__new__(rrc.Collector)
        c.commit = lambda sha: {"tree": "t", "parents": [], "local": local}
        c.diff_files = lambda a, b: ["docs/a.md"]
        c._cached = lambda name, fetch, keep=True: fetch()
        gh = mock.Mock(repository="O/R")
        if error is not None:
            gh.json.side_effect = error
        else:
            gh.json.return_value = doc
        c.gh = gh
        return c

    def test_local_commits_diff_without_the_api(self):
        c = self.collector(local=True)
        self.assertEqual(c.entry_delta("b", "m"), ["docs/a.md"])
        c.gh.json.assert_not_called()

    def test_compare_lists_both_sides_of_a_rename(self):
        doc = {"status": "ahead", "files": [{"filename": "docs/new.md", "previous_filename": "core/old.cpp"}]}
        self.assertEqual(self.collector(doc).entry_delta("b", "m"), ["core/old.cpp", "docs/new.md"])

    def test_a_capped_diverged_or_failed_compare_is_unreadable(self):
        capped = {"status": "ahead", "files": [{"filename": f"docs/{i}.md"} for i in range(300)]}
        for doc in (capped, {"status": "diverged", "files": [{"filename": "docs/a.md"}]},
                    {"status": "ahead", "files": []}):
            self.assertIsNone(self.collector(doc).entry_delta("b", "m"))
        err = urllib.error.HTTPError("u", 404, "gone", {}, None)
        self.assertIsNone(self.collector(error=err).entry_delta("b", "m"))

    @staticmethod
    def paged(pages: dict[int, list[str]], status="ahead"):
        def json(path):
            page = int(urllib.parse.parse_qs(urllib.parse.urlsplit(path).query).get("page", ["1"])[0])
            return {"status": status, "files": [{"filename": f} for f in pages.get(page, [])]}
        return json

    def test_a_compare_past_one_page_reads_every_page(self):
        # A 150-file delta: page 1 is all docs, the code file is on page 2.
        # Reading page 1 alone would call this entry docs-only.
        docs = [f"docs/{i:03}.md" for i in range(100)]
        rest = [f"docs/{i:03}.md" for i in range(100, 149)] + ["core/a.cpp"]
        c = self.collector()
        c.gh.json.side_effect = self.paged({1: docs, 2: rest})
        self.assertEqual(c.entry_delta("b", "m"), sorted(docs + rest))
        self.assertEqual(c.gh.json.call_count, 2)

    def test_a_compare_whose_end_is_never_seen_is_unreadable(self):
        full = {p: [f"docs/{p}-{i}.md" for i in range(100)] for p in (1, 2, 3, 4)}
        c = self.collector()
        c.gh.json.side_effect = self.paged(full)
        self.assertIsNone(c.entry_delta("b", "m"))
        c = self.collector()
        pages = {1: [f"docs/{i}.md" for i in range(100)]}
        def failing(path):
            if "page=2" in path:
                raise urllib.error.HTTPError("u", 502, "bad", {}, None)
            return self.paged(pages)(path)
        c.gh.json.side_effect = failing
        self.assertIsNone(c.entry_delta("b", "m"))

    def test_a_compare_listing_every_file_on_page_one_ends_at_an_empty_page(self):
        files = [f"docs/{i:03}.md" for i in range(150)]
        c = self.collector()
        c.gh.json.side_effect = self.paged({1: files})
        self.assertEqual(c.entry_delta("b", "m"), files)

    def test_a_malformed_later_page_is_unreadable(self):
        # Page 1 is a full page of docs; page 2 is malformed. Treating it as
        # an empty last page would end a truncated delta as docs-only.
        page1 = {"status": "ahead", "files": [{"filename": f"docs/{i:03}.md"} for i in range(100)]}
        for bad in ({}, {"files": []}, {"status": "ahead"}, {"status": "ahead", "files": None},
                    {"status": "ahead", "files": {}}, {"status": "behind", "files": []},
                    {"status": "ahead", "files": ["core/a.cpp"]}, [], None):
            c = self.collector()
            c.gh.json.side_effect = lambda path, bad=bad: bad if "page=2" in path else page1
            self.assertIsNone(c.entry_delta("b", "m"), bad)

    def test_a_group_record_carries_its_macos_check_and_entry_delta(self):
        c = rrc.Collector.__new__(rrc.Collector)
        jobs = [{"id": 5, "name": "macos", "runner_name": "gate-vm-1", "conclusion": "success",
                 "started_at": "2026-11-01T10:00:00Z", "completed_at": "2026-11-01T10:21:00Z"}]
        c.jobs = lambda run_id: jobs
        c.parsed_log = lambda job_id: {"checkout_sha": "m1", "ctest": {"ran": True, "complete": True, "failed": 0},
                                       "tests": [], "receipt_issued": None}
        c.commit = lambda sha: {"tree": "t", "parents": ["b", "h"], "local": True}
        seen = []
        c.entry_delta = lambda base, sha: seen.append((base, sha)) or ["docs/a.md"]
        run = {"id": 1, "head_sha": "m1", "created_at": "2026-11-01T10:00:00Z", "updated_at": None,
               "conclusion": "success"}
        rec = c.run_record(run, "merge_group", 7, "h")[0]
        self.assertEqual((rec["macos_conclusion"], rec["macos_minutes"]), ("success", 21.0))
        self.assertEqual(rec["first_parent_delta_files"], ["docs/a.md"])
        self.assertEqual(seen, [("b", "m1")])

    def test_executable_sources_come_from_link_members_and_object_reads(self):
        link = {"test/x": {"objects": ["a.o"], "members": {"lib.a": ["b.o"]}}}
        deps = {"objects": {"a.o": ["test/x.cpp"], "b.o": ["core/b.cpp", "core/b.hpp"]},
                "members": {"lib.a": {"b.o": ["b.o"]}}}
        self.assertEqual(rrc.Collector._executable_sources("test/x", link, deps),
                         {"test/x.cpp", "core/b.cpp", "core/b.hpp"})
        # Any object without recorded reads makes the source list unknown.
        missing = {"objects": {"a.o": ["test/x.cpp"]}, "members": {"lib.a": {"b.o": ["b.o"]}}}
        self.assertIsNone(rrc.Collector._executable_sources("test/x", link, missing))
        self.assertIsNone(rrc.Collector._executable_sources("test/y", link, deps))
        # A prebuilt archive outside the build tree compiles from no checkout file.
        prebuilt = {"test/x": {"objects": ["a.o"], "members": {"lib.a": ["b.o"], "/opt/sdk/libdawn.a": ["c.o"]}}}
        self.assertEqual(rrc.Collector._executable_sources("test/x", prebuilt, deps),
                         {"test/x.cpp", "core/b.cpp", "core/b.hpp"})

    def test_failing_test_facts_name_tier_inputs_and_sources(self):
        c = rrc.Collector.__new__(rrc.Collector)
        c.reuse_record = lambda run_id: {
            "executables": {"Case A": "test/x"},
            "link": {"test/x": {"objects": ["a.o"], "members": {}}},
            "deps": {"objects": {"a.o": ["test/x.cpp"]}, "members": {}}}
        c.registrations = lambda run_id: {
            "Case A": {"labels": [], "command": ["${CMAKE_BINARY_DIR}/test/x", "Case A"]},
            "fast-one": {"labels": ["pr-fast"], "command": ["${PYTHON}", "t.py"]},
            "bare-script": {"labels": [], "command": ["${PYTHON}", "u.py"]}}
        docs = {"tools/ci/drift_fast.json": {"ctest_labels": ["pr-fast"], "tests": [{"name": "listed"}]},
                "test/ctest_script_inputs/tests/fast-one.json": {"record": {"entry": "t.py",
                                                                            "inputs": ["docs/a.md"]}}}
        c._json_in_clone = lambda rev, path: docs.get(path)
        c._grep_naming = lambda rev, needles, specs: ["test/x.cpp"] if "test/x.cpp" in specs else []
        facts = c.test_facts({"run_id": "1"}, ["Case A", "fast-one", "bare-script", "gone"], "rev", ["docs/a.md"])
        self.assertEqual(facts["Case A"]["kind"], "compiled")
        self.assertEqual(facts["Case A"]["sources_naming_delta"], ["test/x.cpp"])
        self.assertIs(facts["Case A"]["deterministic"], False)
        self.assertEqual((facts["fast-one"]["kind"], facts["fast-one"]["deterministic"]), ("script", True))
        self.assertEqual(facts["fast-one"]["declared_inputs"], ["docs/a.md", "t.py"])
        self.assertEqual((facts["bare-script"]["kind"], facts["bare-script"]["declared_inputs"]), ("script", None))
        self.assertEqual(facts["gone"]["kind"], "unknown")

    def test_landed_predecessors_keep_their_historical_batch_identity(self):
        c = rrc.Collector.__new__(rrc.Collector)
        # All speculative predecessors are on today's main. Only b was on
        # protected main when this batch started; m1 lands during the batch.
        ancestors = {"b": {"b"}, "m1": {"b", "m1"},
                     "m3": {"b", "m1", "m2", "m3"}}
        c._is_ancestor = lambda sha, ref="origin/main": sha in ancestors.get(ref, ancestors["m3"])
        groups = [group(run_id=f"g{i}", pr=i, group_sha=f"m{i}",
                        base_sha="b" if i == 1 else f"m{i - 1}",
                        created_at=f"2026-11-01T10:0{i}:00Z",
                        first_parent_delta_files=["docs/a.md"] if i == 1 else ["core/a.cpp"])
                  for i in range(1, 4)]
        queue = {g["group_sha"]: g for g in groups}
        pushes = [{"head_sha": "b", "created_at": "2026-11-01T09:00:00Z"},
                  {"head_sha": "m1", "created_at": "2026-11-01T10:02:30Z"},
                  {"head_sha": "m3", "created_at": "2026-11-01T11:00:00Z"}]
        for g in groups:
            g["main_base"] = c.main_base(g, queue, pushes)
        later = group(run_id="later", landed=True, created_at="2026-11-01T12:00:00Z")
        outcomes = {"t": [(g, "fail") for g in groups] + [(later, "pass")]}
        self.assertIsNone(rpr._corroborated(groups[0], "t", outcomes))
        self.assertEqual([g["main_base"] for g in groups], ["b"] * 3)
        # Once a push witnessed m3 on main, a new group may use it as its base.
        self.assertEqual(c.main_base(dict(later, base_sha="m3"), queue, pushes), "m3")
        # Independent batches remain usable corroboration (positive control).
        for i, g in enumerate(groups[1:], 1):
            g["main_base"] = f"independent-{i}"
        self.assertEqual(rpr._corroborated(groups[0], "t", outcomes)["rule"], "B")

    def test_unwitnessed_or_incomplete_batch_history_is_unknown(self):
        c = rrc.Collector.__new__(rrc.Collector)
        c._is_ancestor = lambda sha, ref="origin/main": True if ref == "origin/main" else None
        g = group(base_sha="missing")
        push = {"head_sha": "b", "created_at": "2026-09-29T10:00:00Z"}
        self.assertIsNone(c.main_base(g, {}, []))
        self.assertIsNone(c.main_base(g, {}, [push]))
        self.assertIsNone(c.main_base(g, {"missing": g}, [push], max_steps=2))
        # A push in the same timestamp cannot prove it preceded the group.
        c._is_ancestor = lambda sha, ref: True
        self.assertIsNone(c.main_base(g, {}, [dict(push, created_at=g["created_at"])]))

    def test_missing_checkout_does_not_substitute_parent_or_current_declarations(self):
        c = rrc.Collector.__new__(rrc.Collector)
        c.commit = lambda sha: {"local": sha in ("base", "origin/main")}
        record = {"run_id": "1", "checkout_sha": "missing", "base_sha": "base"}
        # Current declarations have removed both the docs input and fast tier.
        docs = {"tools/ci/drift_fast.json": {"tests": [], "ctest_labels": []},
                "test/ctest_script_inputs/tests/t.json": {"record": {"entry": "t.py", "inputs": []}}}
        c._json_in_clone = mock.Mock(side_effect=lambda rev, path: docs.get(path))
        c.reuse_record = mock.Mock(return_value={})
        c.registrations = mock.Mock(return_value={"t": {"labels": [], "command": ["python", "t.py"]}})
        rev = c.facts_rev(record)
        facts = c.test_facts(record, ["t"], rev, ["docs/a.md"])
        self.assertIsNone(rev)
        self.assertIsNone(facts["t"]["deterministic"])
        self.assertIsNone(facts["t"]["declared_inputs"])
        c._json_in_clone.assert_not_called()
        self.assertIsNotNone(rpr.docs_caused({"first_parent_delta_files": ["docs/a.md"],
                                            "delta_cmake_named": [], "entry_test_facts": facts}, "t"))
        # With the tested checkout available, declarations can be read normally.
        c.commit = lambda sha: {"local": True}
        self.assertEqual(c.facts_rev(record), "missing")
        facts = c.test_facts(record, ["t"], "missing", ["docs/a.md"])
        self.assertIs(facts["t"]["deterministic"], False)
        self.assertEqual(facts["t"]["declared_inputs"], ["t.py"])

    def test_record_attribution_preserves_unknown_historical_facts(self):
        with tempfile.TemporaryDirectory() as tmp:
            c = rrc.Collector.__new__(rrc.Collector)
            c.out = Path(tmp)
            c._is_ancestor = lambda sha, ref="origin/main": False
            c.main_push_runs = lambda since: []
            c.commit = lambda sha: None
            c._grep_naming = mock.Mock(return_value=[])
            c.pr_merge = lambda pr: None
            g = group(first_parent_delta_files=["docs/a.md"], macos_conclusion="failure")
            rpr.write_jsonl(c.out / "tests" / "g1.jsonl.gz", [{"test_id": "t", "outcome": "fail"}])
            since = dt.datetime(2026, 9, 29, tzinfo=dt.timezone.utc)
            c.record_attribution([g], since, since + dt.timedelta(days=1))
            self.assertIsNone(g["facts_rev"])
            self.assertIsNone(g["delta_cmake_named"])
            self.assertEqual(g["entry_test_facts"]["t"]["kind"], "unknown")
            c._grep_naming.assert_not_called()

    def test_first_push_run_must_contain_the_merge(self):
        c = rrc.Collector.__new__(rrc.Collector)
        c._is_ancestor = lambda sha, ref: ref == "p2"
        pushes = [{"id": 1, "head_sha": "p0", "created_at": "2026-11-01T09:00:00Z", "conclusion": "success"},
                  {"id": 9, "head_sha": "p2", "created_at": "2026-11-01T10:30:00Z", "conclusion": "cancelled"},
                  {"id": 2, "head_sha": "p1", "created_at": "2026-11-01T11:00:00Z", "conclusion": "failure"},
                  {"id": 3, "head_sha": "p2", "created_at": "2026-11-01T11:30:00Z", "conclusion": "success"}]
        merge = {"merged_at": "2026-11-01T10:00:00Z", "merge_commit_sha": "m"}
        self.assertEqual(c.first_push_containing(merge, pushes)["run_id"], "3")
        self.assertIsNone(c.first_push_containing({"merged_at": None, "merge_commit_sha": "m"}, pushes))

    def test_groups_only_collect_needs_no_head_pairs(self):
        manifest = {"merge_groups": 5, "pairs_with_head_run": 0}
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.object(rrc.Collector, "collect", return_value=manifest) as collect, \
                redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
            rc = rpr.main(["collect", "--since", "2026-10-15", "--out", tmp, "--token", "x", "--groups-only"])
        self.assertEqual(rc, 0)
        self.assertTrue(collect.call_args.kwargs["groups_only"])


class ValidateTests(unittest.TestCase):
    def test_bound_records_pass(self):
        self.assertIsNone(rpr.validate_run(group()))
        self.assertIsNone(rpr.validate_run(head()))

    def test_unbound_records_are_rejected(self):
        self.assertIsNotNone(rpr.validate_run(head(checkout_parents=["b1", "older-head"])))
        self.assertIsNotNone(rpr.validate_run(group(checkout_sha="other")))
        self.assertIsNotNone(rpr.validate_run(head(checkout_sha=None)))
        self.assertIsNotNone(rpr.validate_run(head(base_sha="b9")))


LOG = """\
2026-09-30T19:05:11.2268210Z [command]/opt/homebrew/bin/git log -1 --format=%H
2026-09-30T19:05:11.2328200Z 491da3c2f9351d7ba7da866b8aa028aa6ac0088b
2026-09-30T19:09:34.0705630Z   echo "::notice title=protected receipt issued (macos)::exact-tree receipt for $PR_HEAD_SHA on base $PR_BASE_SHA"
2026-09-30T19:09:34.0705640Z   echo "::warning title=protected receipt NOT issued (macos)::${reason} — the merge group will validate in full"
2026-09-30T19:09:34.1319140Z ctest gate args: label_exclude=validation|^slow$|source-selftest stop_on_failure=--stop-on-failure
2026-09-30T19:09:34.1741680Z Test project /Users/admin/actions-runner/_work/pulp/pulp/build-macos
2026-09-30T19:10:13.5818700Z     1/5 Test #21481: pulp-browser-capture-node-integration .......   Passed   38.26 sec
2026-09-30T19:10:14.5818700Z     2/5 Test     #4: WorkerPool cold-idles workers without blocking later batches ....***Failed    4.46 sec
2026-09-30T19:10:15.5818700Z     3/5 Test     #5: register_font_url: detached worker ....***Skipped   0.01 sec
2026-09-30T19:10:16.5818700Z     4/5 Test     #6: a test whose name says Failed ....   Passed    1.00 sec
2026-09-30T19:10:17.5818700Z           Test     #4: WorkerPool cold-idles workers without blocking later batches ....   Passed    0.50 sec
2026-09-30T19:10:18.5818700Z     5/5 Test     #7: census ....***Timeout 120.01 sec
2026-09-30T19:14:17.8783890Z 80% tests passed, 1 tests failed out of 5
2026-09-30T19:14:18.0000000Z Test project /Users/admin/actions-runner/_work/pulp/pulp/build-macos
2026-09-30T19:14:19.0000000Z     1/1 Test #1: installed-capability ....   Passed    0.96 sec
2026-09-30T19:14:20.0000000Z 100% tests passed, 0 tests failed out of 1
"""


class ParseTests(unittest.TestCase):
    def parse(self, extra: str = "") -> dict:
        return rrc.parse_job_log((LOG + extra).splitlines())

    def test_checkout_and_largest_session(self):
        p = self.parse()
        self.assertEqual(p["checkout_sha"], "491da3c2f9351d7ba7da866b8aa028aa6ac0088b")
        self.assertEqual(p["ctest"]["executed"], 5)
        self.assertEqual(p["ctest"]["selected"], 5)
        self.assertTrue(p["ctest"]["complete"])
        self.assertEqual(p["ctest"]["label_exclude"], "validation|^slow$|source-selftest")

    def test_retry_lines_become_attempts_with_the_final_outcome(self):
        tests = {x["test_id"]: x for x in self.parse()["tests"]}
        retried = tests["WorkerPool cold-idles workers without blocking later batches"]
        self.assertEqual((retried["attempts"], retried["outcome"], retried["duration_s"]), (2, "pass", 4.96))
        self.assertEqual(tests["register_font_url: detached worker"]["outcome"], "skipped")
        self.assertEqual(tests["a test whose name says Failed"]["outcome"], "pass")
        self.assertEqual(tests["census"]["outcome"], "timeout")
        self.assertEqual(self.parse()["ctest"]["failed"], 1)

    def test_receipt_verdict_comes_from_the_rendered_notice_not_the_script(self):
        self.assertIsNone(self.parse()["receipt_issued"])
        issued = "2026-09-30T19:20:00.0000000Z ##[notice]exact-tree receipt for " + "a" * 40 + " on base " + "b" * 40 + "\n"
        self.assertIs(self.parse(issued)["receipt_issued"], True)
        refused = "2026-09-30T19:20:00.0000000Z ##[warning]selection too narrow — the merge group will validate in full\n"
        self.assertIs(self.parse(refused)["receipt_issued"], False)

    def test_a_verbatim_repeated_line_is_not_a_retry(self):
        line = "2026-09-30T19:10:16.5818700Z     4/5 Test     #6: a test whose name says Failed ....   Passed    1.00 sec\n"
        self.assertIn(line, LOG)
        tests = {x["test_id"]: x for x in rrc.parse_job_log(LOG.replace(line, line + line).splitlines())["tests"]}
        self.assertEqual(tests["a test whose name says Failed"]["attempts"], 1)

    def test_log_without_ctest_is_not_complete(self):
        p = rrc.parse_job_log(LOG.splitlines()[:2])
        self.assertEqual((p["ctest"]["ran"], p["ctest"]["complete"]), (False, False))


class CollectControlTests(unittest.TestCase):
    def run_main(self, manifest: dict) -> int:
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.object(rrc.Collector, "collect", return_value=manifest), \
                redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
            return rpr.main(["collect", "--since", "2026-09-01", "--out", tmp, "--token", "x"])

    def test_zero_merge_groups_or_pairs_fails_the_control(self):
        self.assertEqual(self.run_main({"merge_groups": 0, "pairs_with_head_run": 0}), 1)
        self.assertEqual(self.run_main({"merge_groups": 5, "pairs_with_head_run": 0}), 1)
        self.assertEqual(self.run_main({"merge_groups": 5, "pairs_with_head_run": 3}), 0)

    def test_stacked_requires_the_base_to_have_landed_before_the_group(self):
        collector = mock.Mock()
        collector._git.return_value = subprocess.CompletedProcess([], 0)
        g = group(base_sha="q1", created_at="2026-09-29T12:00:00Z")
        queue = {"q1": {"pr": 7}}
        self.assertTrue(rrc._stacked(g, queue, {7: "2026-09-29T12:30:00Z"}, collector))
        self.assertFalse(rrc._stacked(g, queue, {7: "2026-09-29T11:30:00Z"}, collector))
        self.assertIsNone(rrc._stacked(g, queue, {}, collector))
        collector._git.return_value = subprocess.CompletedProcess([], 1)
        self.assertTrue(rrc._stacked(g, queue, {7: "2026-09-29T11:30:00Z"}, collector))


class DriftTests(unittest.TestCase):
    def collector(self, local: bool) -> rrc.Collector:
        c = rrc.Collector.__new__(rrc.Collector)
        c.commit = lambda sha: {"tree": "t", "parents": [], "local": local}
        c.prime_commits = lambda shas: None
        c.diff_files = lambda a, b: {("r1", "m1"): ["docs/a.md"], ("b1", "b2"): ["docs/a.md", "core/x.cpp"]}[(a, b)]
        return c

    def test_local_checkouts_diff_the_trees(self):
        self.assertEqual(self.collector(True).drift(head(), group()), (["docs/a.md"], "trees"))

    def test_unfetchable_checkout_falls_back_to_the_base_superset(self):
        self.assertEqual(self.collector(False).drift(head(), group()), (["docs/a.md", "core/x.cpp"], "bases"))

    def test_identical_trees_have_no_drift(self):
        self.assertEqual(self.collector(False).drift(head(merge_tree="t2"), group()), ([], "trees"))

    def test_different_heads_have_no_base_fallback(self):
        other = group(head_sha="h9", checkout_parents=["b2", "h9"])
        self.assertEqual(self.collector(False).drift(head(), other), (None, None))


class RunRecordTests(unittest.TestCase):
    def record(self, parsed: dict, conclusion: str = "failure") -> dict:
        c = rrc.Collector.__new__(rrc.Collector)
        job = {"id": 5, "name": "macos", "runner_name": "gate-vm-1", "conclusion": conclusion}
        c.jobs = lambda run_id: [job]
        c.parsed_log = lambda job_id: parsed
        c.commit = lambda sha: {"tree": "t", "parents": ["b", "h"], "local": True}
        c.entry_delta = lambda base, sha: ["docs/a.md"]
        run = {"id": 1, "head_sha": "m1", "created_at": "2026-09-01T00:00:00Z", "updated_at": None, "conclusion": "failure"}
        return c.run_record(run, "merge_group", 7, "h")[0]

    def test_failure_after_checkout_without_ctest_is_a_build_failure(self):
        rec = self.record({"checkout_sha": "m1", "ctest": {"ran": False}, "tests": [], "receipt_issued": None})
        self.assertTrue(rec["build_failed"])
        self.assertEqual(rpr.pair_status(rec), "build_failed")

    def test_failure_before_checkout_ran_nothing(self):
        rec = self.record({"checkout_sha": None, "ctest": {}, "tests": [], "receipt_issued": None})
        self.assertFalse(rec["build_failed"])
        self.assertEqual(rec["checkout_sha"], "m1")
        self.assertEqual(rpr.pair_status(rec), "no_suite")


class LogDownloadTests(unittest.TestCase):
    class Resp:
        def __init__(self, body: bytes, declared: int) -> None:
            self.body, self.headers = body, {"Content-Length": str(declared)}
        def read(self) -> bytes:
            return self.body
        def __enter__(self):
            return self
        def __exit__(self, *exc) -> None:
            return None

    def github(self, responses: list) -> rrc.GitHub:
        gh = rrc.GitHub("o/r", "token")
        gh._request = lambda url, accept: responses.pop(0)
        return gh

    def test_a_short_body_is_an_error_not_a_short_log(self):
        gh = self.github([self.Resp(LOG.encode()[:300], len(LOG.encode()))])
        with self.assertRaises(rrc.TruncatedLog):
            gh.job_log_lines(1)

    def test_a_truncated_download_is_retried_and_never_cached_partial(self):
        full = LOG.encode()
        c = rrc.Collector.__new__(rrc.Collector)
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(rrc.time, "sleep"):
            c.cache = Path(tmp)
            c.gh = self.github([self.Resp(full[:300], len(full)), self.Resp(full, len(full))])
            self.assertEqual(c.parsed_log(7)["ctest"]["executed"], 5)
            c.gh = self.github([self.Resp(full[:300], len(full))] * 4)
            self.assertTrue(c.parsed_log(8)["ctest"]["log_unavailable"])
            self.assertTrue((Path(tmp) / f"logs-v{rrc.PARSER_VERSION}" / "7.json.gz").is_file())
            self.assertFalse((Path(tmp) / f"logs-v{rrc.PARSER_VERSION}" / "8.json.gz").exists())


class SourceKeyClassifyTests(unittest.TestCase):
    MAP = {
        "compiled": {"executables": ["test/a"], "sources": ["test/test_a.cpp"]},
        "other-exe": {"executables": ["test/b"], "sources": ["test/test_b.cpp"]},
        "gpu": {"executables": ["test/c"], "sources": [], "resource_locks": ["pulp_gpu"]},
        "browser": {"executables": ["test/d"], "sources": [], "labels": ["browser-capture"]},
        "renamed": {"executables": ["test/gone"], "sources": []},
        "script": {"labels": []},
        "sealed": {"labels": ["hermetic"]},
        "list-drift": {"labels": []},
    }
    ENTRIES = {"script": {"inputs": ["tools/x"]}, "sealed": {"inputs": ["tools/y"]},
               "list-drift": {"inputs": ["tools/z"]}}
    EXES = {"test/a", "test/b", "test/c", "test/d"}

    def run_sets(self, drift, rebuilt=frozenset(), head=None, group=None):
        out = rrc.classify_source_keys(list(drift), list(self.MAP) + ["unmapped"], self.MAP,
                                       head if head is not None else self.ENTRIES,
                                       group if group is not None else self.ENTRIES, set(rebuilt), self.EXES)
        return {v: set(d["run"]) for v, d in out.items()}, out

    def test_unrelated_drift_skips_mapped_tests_but_never_unknown_ones(self):
        runs, _ = self.run_sets(["docs/guide.md"])
        self.assertEqual(runs["per-entry"], {"renamed", "unmapped"})
        self.assertEqual(runs["strict-data"], {"renamed", "unmapped", "gpu", "browser", "script", "list-drift"})

    def test_a_rebuilt_executable_or_drifted_source_runs_its_tests(self):
        runs, _ = self.run_sets(["core/x.cpp"], rebuilt={"test/a"})
        self.assertIn("compiled", runs["per-entry"])
        self.assertNotIn("other-exe", runs["per-entry"])
        self.assertIn("other-exe", self.run_sets(["test/test_b.cpp"])[0]["per-entry"])

    def test_strict_runs_compiled_tests_on_data_and_everything_on_cmake(self):
        runs, out = self.run_sets(["tools/import-design/fixture.json"])
        self.assertNotIn("compiled", runs["per-entry"])
        self.assertIn("compiled", runs["strict-data"])
        self.assertEqual(out["strict-data"]["executables_rebuilt"], 0)
        runs, out = self.run_sets(["test/cmake/x_tests.cmake"])
        self.assertIn("compiled", runs["strict-data"])
        self.assertEqual(out["strict-data"]["executables_rebuilt"], len(self.EXES))
        self.assertEqual(out["per-entry"]["executables_rebuilt"], 0)

    def test_script_tests_follow_their_own_entry(self):
        runs, _ = self.run_sets(["tools/x/run.py"])
        self.assertIn("script", runs["per-entry"])
        self.assertNotIn("sealed", runs["per-entry"])
        changed = dict(self.ENTRIES, sealed={"inputs": ["tools/y", "tools/new"]})
        self.assertIn("sealed", self.run_sets(["docs/a.md"], group=changed)[0]["per-entry"])

    def test_a_list_edit_reruns_declared_scripts_only_at_list_level(self):
        runs, _ = self.run_sets(["test/ctest_script_inputs.json"])
        self.assertNotIn("script", runs["per-entry"])
        self.assertIn("script", runs["list-level"])

    def test_strict_skips_only_hermetic_scripts_and_never_environment_bound_tests(self):
        runs, _ = self.run_sets(["docs/a.md"])
        self.assertNotIn("sealed", runs["strict-data"])
        self.assertIn("script", runs["strict-data"])
        self.assertTrue({"gpu", "browser"} <= runs["strict-data"])
        self.assertFalse({"gpu", "browser"} & runs["per-entry"])

    def test_an_unreadable_list_makes_script_tests_unknown(self):
        runs, _ = self.run_sets(["docs/a.md"], head={})
        self.assertIn("script", runs["per-entry"])
        out = rrc.classify_source_keys(["docs/a.md"], ["script"], self.MAP, None, self.ENTRIES, set(), self.EXES)
        self.assertEqual(out["per-entry"]["run"], ["script"])


class CodemodelTests(unittest.TestCase):
    HEAD = {
        "lib": {"digest": "L1", "type": "STATIC_LIBRARY", "artifacts": ["<build>/libx.a"], "dependencies": []},
        "a": {"digest": "A1", "type": "EXECUTABLE", "artifacts": ["<build>/test/a"], "dependencies": ["lib"]},
        "b": {"digest": "B1", "type": "EXECUTABLE", "artifacts": ["<build>/test/b"], "dependencies": []},
    }

    def group(self, **digests):
        g = json.loads(json.dumps(self.HEAD))
        for name, d in digests.items():
            g.setdefault(name, {"type": "EXECUTABLE", "artifacts": [f"<build>/test/{name}"], "dependencies": []})
            g[name]["digest"] = d
        return g

    def version_bump(self):
        """A VERSION bump as content-keyed digests see it: the CLI and the CLI
        support library re-key directly; their consumers do not."""
        def t(kind, deps=(), art=None, digest="1"):
            return {"type": kind, "digest": digest, "dependencies": list(deps),
                    "artifacts": [] if art is False else [f"<build>/{art}"]}
        head = {"pulp-cli": t("EXECUTABLE", ["cli-support"], "tools/cli/pulp-cli"),
                "cli-support": t("STATIC_LIBRARY", [], "tools/cli/libcli-support.a"),
                "objs": t("OBJECT_LIBRARY", [], "CMakeFiles/objs.dir/o.cpp.o"),
                "iface": t("INTERFACE_LIBRARY", [], False),
                "core": t("STATIC_LIBRARY", [], "core/libcore.a"),
                "spawner": t("EXECUTABLE", ["pulp-cli", "core"], "test/spawner"),
                "linker": t("EXECUTABLE", ["cli-support"], "test/linker"),
                "idle-linker": t("EXECUTABLE", ["cli-support"], "test/idle-linker"),
                "unrecorded": t("EXECUTABLE", ["cli-support"], "test/unrecorded"),
                "unrecorded-spawner": t("EXECUTABLE", ["pulp-cli"], "test/unrecorded-spawner"),
                "obj-user": t("EXECUTABLE", ["objs"], "test/obj-user"),
                "iface-user": t("EXECUTABLE", ["iface"], "test/iface-user"),
                "plain": t("EXECUTABLE", ["core"], "test/plain")}
        group = json.loads(json.dumps(head))
        for n in ("pulp-cli", "cli-support", "objs", "iface"):
            group[n]["digest"] = "2"
        link = {"tools/cli/pulp-cli": {"objects": [], "members": {"tools/cli/libcli-support.a": ["v.cpp.o"]}},
                "test/spawner": {"objects": ["test/CMakeFiles/spawner.dir/s.cpp.o"], "members": {"core/libcore.a": ["c.o"]}},
                "test/linker": {"objects": [], "members": {"tools/cli/libcli-support.a": ["v.cpp.o"]}},
                "test/idle-linker": {"objects": [], "members": {}},
                "test/obj-user": {"objects": ["CMakeFiles/objs.dir/o.cpp.o"], "members": {}},
                "test/iface-user": {"objects": [], "members": {}},
                "test/plain": {"objects": [], "members": {"core/libcore.a": ["c.o"]}}}
        return head, group, link

    def test_a_version_bump_rekeys_link_consumers_not_spawners(self):
        head, group, link = self.version_bump()
        rekeyed, _ = rrc.codemodel_rekeyed(head, group, link=link, link_edges_only=True)
        self.assertEqual(rekeyed, {"tools/cli/pulp-cli", "test/linker", "test/unrecorded", "test/obj-user",
                                   "test/iface-user"})
        # spawners: only a run-time edge to the CLI, recorded link or not;
        # idle-linker: depends on the library but its link pulled nothing
        # from it; plain: unrelated.
        legacy, _ = rrc.codemodel_rekeyed(head, group, link=link)
        self.assertEqual(legacy - rekeyed, {"test/spawner", "test/unrecorded-spawner", "test/idle-linker"})

    def test_a_spawner_of_a_rekeyed_cli_reruns_without_being_rebuilt(self):
        head, group, link = self.version_bump()
        exes = {a["artifacts"][0].removeprefix("<build>/") for a in group.values()
                if a["type"] == "EXECUTABLE"}
        test_map = {"spawns-cli": {"executables": ["test/spawner"], "sources": []},
                    "links-cli": {"executables": ["test/linker"], "sources": []},
                    "plain": {"executables": ["test/plain"], "sources": []}}
        out = rrc.classify_source_keys(["CMakeLists.txt"], list(test_map), test_map, {}, {}, set(), exes,
                                       rrc.codemodel_rekeyed(head, group, link=link, link_edges_only=True),
                                       generated_keyed=True, spawns=SpawnIndex(group),
                                       spawn_scan=rrc.spawn_scan_of({"executables_scanned_for": ["spawns"],
                                                                     "executables_scanned": [], "executables": {}}))
        self.assertEqual(out["cmake-codemodel"]["run"], ["links-cli", "spawns-cli"])
        self.assertEqual(out["cmake-codemodel"]["executables_rebuilt"], 1)   # the linker, not the spawner

    def test_unchanged_codemodel_rekeys_nothing(self):
        self.assertEqual(rrc.codemodel_rekeyed(self.HEAD, self.group()), (set(), {"test/a", "test/b"}))

    def test_a_changed_library_rekeys_its_dependents(self):
        rekeyed, _ = rrc.codemodel_rekeyed(self.HEAD, self.group(lib="L2"))
        self.assertEqual(rekeyed, {"test/a"})

    def test_a_changed_or_new_executable_is_rekeyed(self):
        self.assertEqual(rrc.codemodel_rekeyed(self.HEAD, self.group(b="B2"))[0], {"test/b"})
        self.assertEqual(rrc.codemodel_rekeyed(self.HEAD, self.group(c="C1"))[0], {"test/c"})

    MAP = {"ta": {"executables": ["test/a"], "sources": []}, "tb": {"executables": ["test/b"], "sources": []},
           "tz": {"executables": ["test/z"], "sources": []}}
    EXES = {"test/a", "test/b", "test/z"}

    def classify(self, drift, rekeyed):
        return rrc.classify_source_keys(drift, ["ta", "tb", "tz"], self.MAP, {}, {}, set(), self.EXES,
                                        (rekeyed, {"test/a", "test/b"}))

    def test_a_cmake_change_rekeys_only_what_the_codemodel_moved(self):
        out = self.classify(["test/cmake/x_tests.cmake"], {"test/a"})
        self.assertEqual(set(out["strict-data"]["run"]), {"ta", "tb", "tz"})
        self.assertEqual(set(out["cmake-codemodel"]["run"]), {"ta", "tz"})  # tz: undescribed, keeps strict
        self.assertEqual(out["strict-data"]["executables_rebuilt"], 3)
        self.assertEqual(out["cmake-codemodel"]["executables_rebuilt"], 2)
        self.assertEqual((out["cmake-codemodel"]["described_total"], out["cmake-codemodel"]["described_rebuilt"]), (2, 1))

    def test_without_cmake_drift_an_undescribed_executable_is_not_rebuilt(self):
        out = self.classify(["docs/a.md"], set())
        self.assertEqual(out["cmake-codemodel"]["run"], [])
        self.assertEqual(out["cmake-codemodel"]["executables_rebuilt"], 0)

    def test_a_source_byte_change_under_an_equal_digest_still_runs_its_test(self):
        # The codemodel digest hashes source paths, not their bytes: an edit
        # to a.cpp leaves every digest equal, so nothing is re-keyed. The test
        # still runs because the supplied rebuilt set ({"test/a"}, standing in
        # for the Ninja graph result) names its executable. This test covers
        # that one input only; the classifier also matches drift against each
        # test's mapped sources.
        rekeyed, described = rrc.codemodel_rekeyed(self.HEAD, self.group())
        self.assertEqual(rekeyed, set())
        out = rrc.classify_source_keys(["core/a.cpp"], ["ta", "tb", "tz"], self.MAP, {}, {}, {"test/a"},
                                       self.EXES, (rekeyed, described))
        for variant in ("cmake-codemodel", "manifest-data"):
            self.assertEqual(out[variant]["run"], ["ta"], variant)

    def test_the_data_rule_still_holds(self):
        out = self.classify(["tools/fixture.json"], set())
        self.assertEqual(set(out["cmake-codemodel"]["run"]), {"ta", "tb", "tz"})

    def test_a_dependency_pin_bump_rekeys_every_consumer(self):
        for pin in ("tools/deps/manifest.json", "tools/cmake/PulpDependencies.cmake", "tools/cmake/PulpFetchContent.cmake"):
            out = self.classify([pin], set())
            for variant in ("strict-data", "cmake-codemodel"):
                self.assertEqual(set(out[variant]["run"]), {"ta", "tb", "tz"}, (pin, variant))
                self.assertEqual(out[variant]["executables_rebuilt"], 3, (pin, variant))

    def test_a_root_cmakelists_change_rekeys_every_consumer(self):
        out = self.classify(["CMakeLists.txt"], set())
        self.assertEqual(set(out["cmake-codemodel"]["run"]), {"ta", "tb", "tz"})
        self.assertEqual(out["cmake-codemodel"]["executables_rebuilt"], 3)
        out = self.classify(["test/cmake/x_tests.cmake"], set())
        self.assertEqual(set(out["cmake-codemodel"]["run"]), {"tz"})  # a manifest edit stays target-granular

    def test_commit_bound_executables_rebuild_and_rerun_in_every_pair(self):
        out = rrc.classify_source_keys(["docs/a.md"], ["ta", "tb", "tz"], self.MAP, {}, {}, set(), self.EXES,
                                       (set(), {"test/a", "test/b"}), frozenset({"test/b"}))
        for variant in ("strict-data", "cmake-codemodel"):
            self.assertEqual(out[variant]["run"], ["tb"], variant)
            self.assertEqual(out[variant]["executables_rebuilt"], 1, variant)
        self.assertEqual(out["per-entry"]["run"], [])

    def test_a_rebuilt_spawned_executable_reruns_the_test_that_depends_on_it(self):
        # tb's executable depends (add_dependencies) on the tool test/tool;
        # only the tool's source drifted.
        out = rrc.classify_source_keys(["tools/x/tool.cpp"], ["ta", "tb"], self.MAP, {}, {}, {"test/tool"},
                                       self.EXES | {"test/tool"}, (set(), {"test/a", "test/b", "test/tool"}),
                                       spawns=self.spawns(b=["tool"]))
        for variant in ("strict-data", "cmake-codemodel"):
            self.assertEqual(out[variant]["run"], ["tb"], variant)
            self.assertEqual(out[variant]["executables_rebuilt"], 0, variant)  # the tests' own binaries stay
        self.assertEqual(out["per-entry"]["run"], [])

    def test_a_rebuilt_undeclared_tool_reruns_every_compiled_test(self):
        out = rrc.classify_source_keys(["tools/x/tool.cpp"], ["ta", "tb"], self.MAP, {}, {}, {"test/tool"},
                                       self.EXES | {"test/tool"}, (set(), {"test/a", "test/b", "test/tool"}),
                                       spawnable=frozenset({"test/tool"}))
        for variant in ("strict-data", "cmake-codemodel"):
            self.assertEqual(out[variant]["run"], ["ta", "tb"], variant)
            self.assertEqual(out[variant]["spawnable_rebuilt"], ["test/tool"], variant)
        for variant in ("strict-data", "cmake-codemodel"):
            self.assertEqual((out[variant]["spawnable_fallback"], out[variant]["fallback_only_tests"]), (True, 2))
        # The same fallback under a data drift costs nothing: the data rule already reruns them.
        free = rrc.classify_source_keys(["tools/x/tool.cpp", "tools/x/fixture.json"], ["ta", "tb"], self.MAP, {}, {},
                                        {"test/tool"}, self.EXES | {"test/tool"},
                                        (set(), {"test/a", "test/b", "test/tool"}), spawnable=frozenset({"test/tool"}))
        self.assertEqual((free["cmake-codemodel"]["spawnable_fallback"], free["cmake-codemodel"]["fallback_only_tests"]),
                         (True, 0))
        p = dict(pair(), source_key={"cmake-codemodel-recorded": out["cmake-codemodel"]}, source_key_head_run_id="p1")
        result = rpr.score(rpr.Corpus([group(), head()], [p], tests={"g1": [t("ta"), t("tb")], "p1": [t("ta"), t("tb")]}),
                           "source-key-codemodel-recorded")
        self.assertEqual((result["spawnable_fallback_pairs"], result["fallback_only_rerun_pairs"]), (1, 1))
        quiet = rrc.classify_source_keys(["docs/a.md"], ["ta", "tb"], self.MAP, {}, {}, set(),
                                         self.EXES | {"test/tool"}, (set(), {"test/a", "test/b", "test/tool"}),
                                         spawnable=frozenset({"test/tool"}))
        self.assertEqual(quiet["cmake-codemodel"]["run"], [])

    @staticmethod
    def spawns(**deps):
        """A SpawnIndex over test executables a, b and tools test/tool and
        module test/mod.so, with the given add_dependencies edges."""
        targets = {n: {"type": "EXECUTABLE", "artifacts": [f"<build>/test/{n}"], "dependencies": deps.get(n, [])}
                   for n in ("a", "b", "tool")}
        targets["mod"] = {"type": "MODULE_LIBRARY", "artifacts": ["<build>/test/mod.so"], "dependencies": []}
        return SpawnIndex(targets)

    def scanned(self, rebuilt, scan, modules=frozenset(), rebuilt_modules=frozenset(), drift=("tools/x/tool.cpp",)):
        return rrc.classify_source_keys(list(drift), ["ta", "tb"], self.MAP, {}, {}, set(rebuilt),
                                        self.EXES | {"test/tool"}, (set(), {"test/a", "test/b", "test/tool"}),
                                        spawns=self.spawns(), spawnable=frozenset({"test/tool"}), spawn_scan=scan,
                                        modules=frozenset(modules), rebuilt_modules=frozenset(rebuilt_modules))

    @staticmethod
    def scan(scanned, **entries):
        return rrc.spawn_scan_of({"executables_scanned_for": ["data", "spawns"], "executables_scanned": list(scanned),
                                  "executables": dict(entries)})

    def test_a_scanned_clean_executable_skips_the_spawnable_fallback(self):
        out = self.scanned({"test/tool"}, self.scan(["a", "b", "tool"]))
        for variant in ("strict-data", "cmake-codemodel"):
            self.assertEqual(out[variant]["run"], [], variant)
            self.assertEqual((out[variant]["fallback_only_tests"], out[variant]["fallback_only_tests_legacy"]), (0, 2))
            self.assertTrue(out[variant]["spawn_scanned"])

    def test_an_executable_the_scan_did_not_cover_keeps_the_fallback(self):
        out = self.scanned({"test/tool"}, self.scan(["a", "tool"]))       # b added after the scan
        self.assertEqual(out["cmake-codemodel"]["run"], ["tb"])
        self.assertEqual(out["cmake-codemodel"]["fallback_only_tests"], 1)
        quiet = self.scanned(set(), self.scan(["a", "tool"]), drift=("docs/a.md",))
        self.assertEqual(quiet["cmake-codemodel"]["run"], [])             # nothing it could reach was rebuilt

    def test_no_scan_or_an_older_list_keeps_the_fallback_for_every_test(self):
        for scan in (None, rrc.spawn_scan_of({"executables": {}}),
                     rrc.spawn_scan_of({"executables_scanned_for": ["data"], "executables_scanned": ["a", "b"]})):
            out = self.scanned({"test/tool"}, scan)
            self.assertEqual(out["cmake-codemodel"]["run"], ["ta", "tb"], scan)
            self.assertFalse(out["cmake-codemodel"]["spawn_scanned"])

    def test_spawn_states_declared_and_none_are_clean_anything_else_always_runs(self):
        names = ["a", "b", "tool"]
        clean = self.scanned({"test/tool"}, self.scan(names, a={"spawns": "declared"}, b={"spawns": "none"}))
        self.assertEqual(clean["cmake-codemodel"]["run"], [])
        for state in ("undeclared", "untracked", "maybe"):
            out = self.scanned(set(), self.scan(names, b={"spawns": state}), drift=("docs/a.md",))
            self.assertEqual(out["cmake-codemodel"]["run"], ["tb"], state)  # nothing rebuilt, still runs
            self.assertEqual(out["cmake-codemodel"]["spawn_undeclared_tests"], 1, state)
            self.assertEqual(out["per-entry"]["run"], [], state)            # not a strict variant

    @staticmethod
    def data_scan(scanned, **entries):
        """A data scan that detected its declared readers (enough known
        readers `k*` ride along that the scan proves it saw something)."""
        known = {f"k{i}": {"data": "declared", "inputs": [f"test/fixtures/k{i}"], "detected_sources": ["test/k.cpp"]}
                 for i in range(rrc.DATA_SCAN_MIN_DETECTED_READERS)}
        entries = {**known, **{n: {"detected_sources": ["test/x.cpp"], **e} for n, e in entries.items()}}
        return rrc.spawn_scan_of({"executables_scanned_for": ["data", "spawns"], "executables_scanned": list(scanned),
                                  "executables": entries}, "data")

    def test_a_data_scan_that_cannot_show_it_saw_its_readers_is_not_trusted(self):
        def doc(seen, blind=0):
            detected = [["s"]] * seen + [[]] * blind
            return {"executables_scanned_for": ["data"], "executables_scanned": ["a", "b"],
                    "executables": {f"r{i}": {"data": "declared", "inputs": ["x"], "detected_sources": d}
                                    for i, d in enumerate(detected)}}
        floor = rrc.DATA_SCAN_MIN_DETECTED_READERS
        self.assertEqual(floor, 20)
        self.assertIsNotNone(rrc.spawn_scan_of(doc(floor), "data"))
        self.assertIsNone(rrc.spawn_scan_of(doc(0, 30), "data"))                # blind: nothing detected
        self.assertIsNone(rrc.spawn_scan_of(doc(floor - 1), "data"))            # every reader seen, too few of them
        self.assertIsNone(rrc.spawn_scan_of(doc(1), "data"))                    # 1 of 1 is 100% and still not enough
        self.assertIsNone(rrc.spawn_scan_of(doc(28, 6), "data"))                # 28 of 34 is below the share
        self.assertIsNotNone(rrc.spawn_scan_of(doc(29, 5), "data"))             # 29 of 34 meets it
        legacy = doc(floor)
        del legacy["executables"]["r0"]["detected_sources"]
        self.assertIsNone(rrc.spawn_scan_of(legacy, "data"))                    # the list cannot show it
        self.assertIsNone(rrc.spawn_scan_of({**doc(0), "executables": {}}, "data"))  # no known reader at all
        self.assertIsNotNone(rrc.spawn_scan_of({**doc(0), "executables": {}, "executables_scanned_for": ["spawns"]},
                                               "spawns"))                       # the spawn scan is not gated

    def test_the_data_manifest_scopes_the_data_rule_per_executable(self):
        drift = ["tools/scripts/foo.py"]   # runtime surface, not a declared input of either test
        scan = self.data_scan(["a", "b", "tool"], a={"data": "declared", "inputs": ["test/fixtures/a"]})

        def run(scan, drift=drift):
            return rrc.classify_source_keys(drift, ["ta", "tb"], self.MAP, {}, {}, set(), self.EXES | {"test/tool"},
                                            (set(), {"test/a", "test/b", "test/tool"}), data_scan=scan)
        out = run(scan)
        self.assertEqual(out["cmake-codemodel"]["run"], ["ta", "tb"])      # the broad rule: every compiled test
        self.assertEqual(out["manifest-data"]["run"], [])
        self.assertTrue(out["manifest-data"]["data_scanned"])
        self.assertEqual(run(scan, ["test/fixtures/a/x.json"])["manifest-data"]["run"], ["ta"])  # a declared input
        undeclared = self.data_scan(["a", "b"], b={"data": "undeclared", "inputs": []})
        self.assertEqual(run(undeclared)["manifest-data"]["run"], ["tb"])  # undeclared reads: any surface drift
        self.assertEqual(run(self.data_scan(["a"]))["manifest-data"]["run"], ["tb"])  # b not scanned
        self.assertEqual(run(None)["manifest-data"]["run"], ["ta", "tb"])  # no scan: the broad rule
        older = rrc.spawn_scan_of({"executables_scanned_for": ["spawns"], "executables_scanned": ["a", "b"]}, "data")
        self.assertIsNone(older)
        odd = self.data_scan(["a", "b"], a={"data": "partly"})
        self.assertEqual(run(odd)["manifest-data"]["run"], ["ta"])         # an unknown state fails closed
        self.assertEqual(run(scan, ["docs/a.md"])["manifest-data"]["run"], [])
        # A tree walker, or a state this reader does not know, is hit by any
        # drift, docs included; undeclared reads only by runtime surface.
        walker = self.data_scan(["a", "b"], a={"data": "whole_checkout"}, b={"data": "undeclared"})
        self.assertEqual(run(walker, ["docs/a.md"])["manifest-data"]["run"], ["ta"])
        self.assertEqual(run(odd, ["docs/a.md"])["manifest-data"]["run"], ["ta"])
        self.assertEqual(run(walker, [])["manifest-data"]["run"], [])

    def outputs(self, drift, hashed, changed, rebuilt=frozenset(), **kw):
        return rrc.classify_source_keys(list(drift), ["ta", "tb"], self.MAP, {}, {}, set(rebuilt), self.EXES | {"test/tool"},
                                        (set(), {"test/a", "test/b", "test/tool"}),
                                        outputs=(frozenset(hashed), frozenset(changed)), **kw)

    def test_output_key_rebuilds_only_executables_whose_bytes_changed(self):
        hashed = {"test/a", "test/b", "test/tool"}
        out = self.outputs(["CMakeLists.txt"], hashed, {"test/b"})   # a version stamp re-keys everything
        self.assertEqual(out["cmake-codemodel"]["run"], ["ta", "tb"])
        self.assertEqual(out["output-key"]["run"], ["tb"])
        self.assertEqual(self.outputs(["CMakeLists.txt"], hashed, set())["output-key"]["run"], [])
        # Commit-bound by the learned list, yet the bytes came out the same.
        bound = self.outputs(["docs/a.md"], hashed, set(), commit_bound=frozenset({"test/a"}))
        self.assertEqual((bound["cmake-codemodel"]["run"], bound["output-key"]["run"]), (["ta"], []))

    def test_output_key_keeps_the_source_key_where_no_hash_was_recorded(self):
        out = self.outputs(["CMakeLists.txt"], {"test/b"}, set())
        self.assertEqual(out["output-key"]["run"], ["ta"])            # a has no hash: the stamp still reaches it
        source_only = self.outputs(["test/test_a.cpp"], {"test/b"}, set(), rebuilt={"test/a", "test/b"})
        self.assertEqual(source_only["output-key"]["run"], ["ta"])    # a: its source reached it; b: same bytes
        none = rrc.classify_source_keys(["CMakeLists.txt"], ["ta"], self.MAP, {}, {}, set(), self.EXES,
                                        (set(), {"test/a"}))
        self.assertNotIn("output-key", none)                          # no hashes: no variant

    def test_output_key_reruns_a_test_whose_spawned_tool_changed_bytes(self):
        out = self.outputs(["docs/a.md"], {"test/a", "test/b", "test/tool"}, {"test/tool"},
                           spawns=self.spawns(b=["tool"]), spawnable=frozenset({"test/tool"}),
                           spawn_scan=self.scan(["a", "b", "tool"]))
        self.assertEqual(out["output-key"]["run"], ["tb"])
        self.assertEqual(out["output-key"]["executables_rebuilt"], 0)  # the tests' own binaries are unchanged

    def test_recorded_outputs_compare_only_executables_both_jobs_hashed(self):
        self.assertEqual(rrc.recorded_outputs({"a": "1", "b": "2", "c": "3"}, {"a": "1", "b": "9"}, ["a", "b", "c", "d"]),
                         (frozenset({"a", "b"}), frozenset({"b"})))
        self.assertIsNone(rrc.recorded_outputs(None, {"a": "1"}, ["a"]))

    def test_a_rebuilt_module_triggers_the_fallback_and_reaches_its_loader(self):
        scan = self.scan(["a", "tool"])
        out = self.scanned(set(), scan, modules={"test/mod.so"}, rebuilt_modules={"test/mod.so"})
        self.assertEqual(out["cmake-codemodel"]["run"], ["tb"])           # b unscanned: a module may reach it
        self.assertEqual(out["cmake-codemodel"]["spawnable_rebuilt"], ["test/mod.so"])
        idle = self.scanned(set(), scan, modules={"test/mod.so"})
        self.assertEqual(idle["cmake-codemodel"]["run"], [])
        loader = rrc.classify_source_keys(["docs/a.md"], ["ta", "tb"], self.MAP, {}, {}, set(),
                                          self.EXES | {"test/tool"}, (set(), {"test/a", "test/b", "test/tool"}),
                                          spawns=self.spawns(a=["mod"]), spawn_scan=self.scan(["a", "b", "tool"]),
                                          modules=frozenset({"test/mod.so"}),
                                          rebuilt_modules=frozenset({"test/mod.so"}))
        self.assertEqual(loader["cmake-codemodel"]["run"], ["ta"])          # its closure holds the module
        widened = self.scanned(set(), self.scan(["a", "tool"]), modules={"test/mod.so"},
                               drift=("CMakeLists.txt", "cmake/x.cmake"))
        self.assertIn("test/mod.so", widened["strict-data"]["spawnable_rebuilt"])  # a CMake change rebuilds all

    def test_an_absent_input_is_hit_by_its_creation(self):
        self.assertTrue(rrc._declared_hit(["!pulp.toml"], ["pulp.toml"]))
        self.assertFalse(rrc._declared_hit(["!pulp.toml"], ["docs/pulp.toml.md"]))

    def test_a_directory_input_is_hit_by_files_beneath_it(self):
        self.assertTrue(rrc._declared_hit(["test/fixtures/timeline"], ["test/fixtures/timeline/a/b.json"]))
        self.assertTrue(rrc._declared_hit(["tools/x/"], ["tools/x/tool.cpp"]))
        self.assertFalse(rrc._declared_hit(["tools/x"], ["tools/xy/a.cpp"]))     # a sibling with the same prefix

    def test_no_codemodel_writes_no_variant(self):
        out = rrc.classify_source_keys([], ["ta"], self.MAP, {}, {}, set(), self.EXES)
        self.assertNotIn("cmake-codemodel", out)

    def test_codemodel_targets_read_from_the_reuse_record_artifact(self):
        buf = io.BytesIO()
        with zipfile.ZipFile(buf, "w") as zf:
            zf.writestr("codemodel-abc.json", json.dumps({"targets": {"a": dict(self.HEAD["a"], sources="s")}}))
            zf.writestr("job.json", json.dumps({"platform": "darwin-arm64"}))
        gh = mock.Mock()
        gh.repository = "o/r"
        gh.json.return_value = {"artifacts": [{"name": "reuse-record-macos", "expired": False,
                                               "archive_download_url": "https://x/zip"}]}
        resp = mock.MagicMock()
        resp.__enter__.return_value.read.return_value = buf.getvalue()
        gh._request.return_value = resp
        c = rrc.Collector.__new__(rrc.Collector)
        with tempfile.TemporaryDirectory() as tmp:
            c.cache, c.gh = Path(tmp), gh
            self.assertEqual(c.codemodel_targets("9"), {"a": self.HEAD["a"]})
            gh.json.return_value = {"artifacts": []}
            self.assertIsNone(c.codemodel_targets("10"))


class FakeGraph:
    """A Ninja graph in the affected_tests_shadow shape: sources and headers
    map to objects, objects to archives."""
    def __init__(self, root: str, build: str) -> None:
        self.root, self.build_dir = root, build
        self.src_to_out = {
            f"{root}/core/a.cpp": {"core/CMakeFiles/a.dir/a.cpp.o"},
            f"{root}/core/a.hpp": {"core/CMakeFiles/a.dir/a.cpp.o"},
            f"{root}/core/b.cpp": {"core/CMakeFiles/a.dir/b.cpp.o"},
            f"{root}/test/t.cpp": {"test/CMakeFiles/old-name.dir/t.cpp.o"},
        }
        self.fwd = {"core/CMakeFiles/a.dir/a.cpp.o": {"core/liba.a"},
                    "core/CMakeFiles/a.dir/b.cpp.o": {"core/liba.a"}}

    def norm(self, p: str) -> str:
        return p if os.path.isabs(p) else os.path.join(self.build_dir, p)

    def affected_outputs(self, changed: list[str]) -> set[str]:
        return {self.norm(o) for f in changed for o in self.src_to_out.get(f, ())}


class RecordedGraphTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.root, self.build = os.path.join(self.tmp, "src"), os.path.join(self.tmp, "build")
        os.makedirs(self.root), os.makedirs(self.build)
        self.index = rrc.GraphIndex(FakeGraph(os.path.realpath(self.root), os.path.realpath(self.build)),
                                    Path(self.root), Path(self.build))
        # Executables named as the CURRENT build names them; the graph knew
        # the test source under another target.
        self.link = {
            "test/group-a": {"objects": ["test/CMakeFiles/group-a.dir/t.cpp.o"], "members": {"core/liba.a": ["a.cpp.o"]}},
            "test/group-b": {"objects": ["test/CMakeFiles/group-b.dir/new_test.cpp.o"],
                             "members": {"core/liba.a": ["b.cpp.o"], "/sdk/libskia.a": ["x.o"]}},
            "test/group-c": {"objects": [], "members": {"core/liba.a": ["added_since.cpp.o"]}},
        }

    def tearDown(self):
        import shutil
        shutil.rmtree(self.tmp)

    def test_object_paths_name_their_sources(self):
        self.assertEqual(rrc.object_source("test/CMakeFiles/x.dir/support/w.cpp.o"), "test/support/w.cpp")
        self.assertEqual(rrc.object_source("tools/cli/CMakeFiles/x.dir/__/__/core/a.cpp.o"), "core/a.cpp")
        self.assertIsNone(rrc.object_source("CMakeFiles/x.dir/__/__/outside.cpp.o"))
        self.assertIsNone(rrc.object_source("libfoo.a"))

    def test_a_header_reaches_executables_through_the_members_they_pulled(self):
        self.assertEqual(rrc.recorded_rebuilt(self.link, ["core/a.hpp"], self.index),
                         {"test/group-a", "test/group-b", "test/group-c"})  # b, c: header drift reaches unknown sources

    def test_a_source_reaches_only_its_own_objects_under_a_new_executable_name(self):
        self.assertEqual(rrc.recorded_rebuilt(self.link, ["test/t.cpp"], self.index), {"test/group-a"})
        self.assertEqual(rrc.recorded_rebuilt(self.link, ["core/b.cpp"], self.index), {"test/group-b"})

    def test_an_unknown_member_or_object_is_reached_by_its_own_source(self):
        self.assertEqual(rrc.recorded_rebuilt(self.link, ["core/added_since.cpp"], self.index), {"test/group-c"})
        self.assertEqual(rrc.recorded_rebuilt(self.link, ["test/new_test.cpp"], self.index), {"test/group-b"})

    def deps(self, stale=()):
        """Recorded object deps for self.link: the executables' own objects
        and the member b.cpp.o; added_since.cpp.o is not placed."""
        objects = {"<build>/test/CMakeFiles/group-a.dir/t.cpp.o": ["<src>/test/t.cpp", "<src>/core/a.hpp",
                                                                  "<build>/pch/cmake_pch.hxx"],
                   "<build>/test/CMakeFiles/group-b.dir/new_test.cpp.o": ["<src>/test/new_test.cpp"],
                   "<build>/pch/cmake_pch.hxx.pch": ["<src>/core/in_pch.hpp"],
                   "<build>/core/CMakeFiles/liba.dir/b.cpp.o": ["<src>/core/b.cpp", "<src>/core/b.hpp"],
                   "<build>/core/CMakeFiles/liba.dir/a.cpp.o": ["<src>/core/a.cpp"]}
        headers = sorted({h for hs in objects.values() for h in hs})
        return rrc.recorded_deps({"schema": "pulp-object-deps/v1", "headers": headers, "stale": list(stale),
                                  "objects": {o: [headers.index(h) for h in hs] for o, hs in objects.items()},
                                  "members": {"<build>/core/liba.a": {
                                      "a.cpp.o": ["<build>/core/CMakeFiles/liba.dir/a.cpp.o"],
                                      "b.cpp.o": ["<build>/core/CMakeFiles/liba.dir/b.cpp.o"]}}})

    def test_recorded_deps_reach_exactly_the_objects_that_read_a_header(self):
        deps = self.deps()
        # a.hpp: only group-a's own object read it. Without deps every
        # executable with an unplaced member (b, c) is reached too.
        self.assertEqual(rrc.recorded_rebuilt(self.link, ["core/a.hpp"], self.index, deps=deps),
                         {"test/group-a", "test/group-c"})       # c: added_since.cpp.o is not placed
        self.assertEqual(rrc.recorded_rebuilt(self.link, ["core/b.hpp"], self.index, deps=deps),
                         {"test/group-b", "test/group-c"})       # b pulled the member that read it
        self.assertEqual(rrc.recorded_rebuilt(self.link, ["core/other.hpp"], self.index, deps=deps),
                         {"test/group-c"})                       # nothing placed read it

    def test_a_precompiled_header_passes_on_what_it_read(self):
        self.assertEqual(rrc.recorded_rebuilt(self.link, ["core/in_pch.hpp"], self.index, deps=self.deps()),
                         {"test/group-a", "test/group-c"})

    def test_a_stale_or_unreadable_deps_record_falls_back(self):
        # group-b's own object is placed and read no drifted file, so a
        # header drift misses it; marked stale it falls back, and the graph
        # never compiled its source, so any header drift reaches it.
        self.assertNotIn("test/group-b", rrc.recorded_rebuilt(self.link, ["core/other.hpp"], self.index,
                                                              deps=self.deps()))
        stale = self.deps(stale=["<build>/test/CMakeFiles/group-b.dir/new_test.cpp.o"])
        self.assertNotIn("test/CMakeFiles/group-b.dir/new_test.cpp.o", stale["objects"])
        self.assertIn("test/group-b", rrc.recorded_rebuilt(self.link, ["core/other.hpp"], self.index, deps=stale))
        self.assertIsNone(rrc.recorded_deps({"schema": "pulp-object-deps/v9", "objects": {"x": []}}))
        self.assertIsNone(rrc.recorded_deps(None))

    def test_docs_and_pinned_archives_rebuild_nothing(self):
        self.assertEqual(rrc.recorded_rebuilt(self.link, ["docs/a.md", "tools/x.json"], self.index), set())

    def test_annotate_writes_recorded_variants_from_the_group_record(self):
        import gzip
        corpus = Path(self.tmp) / "corpus"
        rpr.write_jsonl(corpus / "runs.jsonl", [group(), head()])
        p = pair(drift=("test/t.cpp",))
        rpr.write_jsonl(corpus / "pairs.jsonl", [p])
        rpr.write_jsonl(corpus / "tests" / "g1.jsonl.gz", [t("ta"), t("tb")])
        targets = {"x": {"digest": "d", "type": "EXECUTABLE", "artifacts": ["<build>/test/group-a"], "dependencies": []},
                   "y": {"digest": "e", "type": "EXECUTABLE", "artifacts": ["<build>/test/group-b"], "dependencies": []}}
        cache = corpus / "cache" / "record-v8"
        cache.mkdir(parents=True)
        # group-a is rebuilt but its bytes came out the same (over-approximation);
        # group-b's bytes changed but nothing in the drift reaches it: the
        # control must name it.
        for run_id, rec in (("p1", {"targets": targets, "link": None, "executables": None,
                                    "binaries": {"test/group-a": "1", "test/group-b": "2", "test/group-c": "3"}}),
                            ("g1", {"targets": targets, "link": self.link,
                                    "executables": {"ta": "test/group-a", "tb": "test/group-b"},
                                    "binaries": {"test/group-a": "1", "test/group-b": "2x", "test/group-c": "3"}})):
            with gzip.open(cache / f"{run_id}.json.gz", "wt") as fh:
                json.dump(rec, fh)
        graph = self.index.graph
        result = rrc.annotate_source_keys(corpus, Path(self.tmp), graph, Path(self.root), Path(self.build),
                                          {}, None, mock.Mock())
        self.assertEqual(result["commit_bound_executables"], [])  # no pair checked out the same tree
        self.assertEqual(result["pairs_with_recorded_graph"], 1)
        keys = next(rpr.read_jsonl(corpus / "pairs.jsonl"))["source_key"]
        self.assertEqual(keys["cmake-codemodel-recorded"]["run"], ["ta"])  # t.cpp drifted: group-a only
        self.assertEqual(keys["cmake-codemodel-recorded"]["unreached_changed_binaries"], ["test/group-b"])
        self.assertEqual(keys["cmake-codemodel-recorded"]["unreached_kinds"], {"test/group-b": "backs_test"})
        self.assertEqual(keys["cmake-codemodel-recorded"]["binaries_compared"], 3)
        self.assertEqual(keys["cmake-codemodel-recorded"]["rebuilt_identical_binaries"], 1)
        p2 = dict(pair(drift=("test/t.cpp",)), source_key=keys, source_key_head_run_id="p1")
        result = rpr.score(rpr.Corpus([group(), head()], [p2], tests={"g1": [t("ta"), t("tb")], "p1": [t("ta"), t("tb")]}),
                           "source-key-codemodel-recorded")
        self.assertEqual((result["unreached_changed_binaries"], result["verdict"]), (1, "UNSAFE: changed binaries not rebuilt"))
        self.assertEqual((keys["cmake-codemodel-recorded"]["executables_rebuilt"],
                          keys["cmake-codemodel-recorded"]["executables_total"]), (1, 2))  # only executables the tests run

    def test_the_binary_control_covers_rebuilt_executables_no_test_runs(self):
        """A changed binary no group test runs (a spawned tool, a bench) is
        checked against everything the variant rebuilds, not only the
        executables behind the group's tests."""
        import gzip
        targets = {n: {"digest": "d", "type": "EXECUTABLE", "artifacts": [f"<build>/test/{n}"], "dependencies": []}
                   for n in ("group-a", "group-b", "group-c")}

        def unreached(drift, run_id):
            corpus = Path(self.tmp) / f"ctl-{run_id}"
            rpr.write_jsonl(corpus / "runs.jsonl", [group(), head()])
            rpr.write_jsonl(corpus / "pairs.jsonl", [pair(drift=drift)])
            rpr.write_jsonl(corpus / "tests" / "g1.jsonl.gz", [t("ta")])
            cache = corpus / "cache" / "record-v8"
            cache.mkdir(parents=True)
            for rid, rec in (("p1", {"link": None, "executables": None, "binaries": {"test/group-c": "3"}}),
                             ("g1", {"link": self.link, "executables": {"ta": "test/group-a"},
                                     "binaries": {"test/group-c": "3x"}})):
                with gzip.open(cache / f"{rid}.json.gz", "wt") as fh:
                    json.dump({"targets": targets, **rec}, fh)
            rrc.annotate_source_keys(corpus, Path(self.tmp), self.index.graph, Path(self.root), Path(self.build),
                                     {}, None, mock.Mock())
            return next(rpr.read_jsonl(corpus / "pairs.jsonl"))["source_key"]["cmake-codemodel-recorded"][
                "unreached_changed_binaries"]
        self.assertEqual(unreached(("core/added_since.cpp",), "reached"), [])        # rebuilt, no test runs it
        self.assertEqual(unreached(("test/t.cpp",), "missed"), ["test/group-c"])     # changed and not rebuilt
        kinds = next(rpr.read_jsonl(Path(self.tmp) / "ctl-missed" / "pairs.jsonl"))["source_key"][
            "cmake-codemodel-recorded"]["unreached_kinds"]
        self.assertEqual(kinds, {"test/group-c": "neither"})
        # The same miss labelled by what reaches it: a test spawning it, or a test running it.
        targets["group-a"]["dependencies"] = ["group-c"]
        unreached(("test/t.cpp",), "spawned")
        self.assertEqual(next(rpr.read_jsonl(Path(self.tmp) / "ctl-spawned" / "pairs.jsonl"))["source_key"][
            "cmake-codemodel-recorded"]["unreached_kinds"], {"test/group-c": "spawnable"})

    def test_a_recorded_module_is_rebuilt_only_by_drift_its_link_reaches(self):
        import gzip
        targets = {n: {"digest": "d", "type": "EXECUTABLE", "artifacts": [f"<build>/test/{n}"], "dependencies": []}
                   for n in ("group-a", "group-b")}
        targets["plug"] = {"digest": "m", "type": "MODULE_LIBRARY", "artifacts": ["<build>/test/plug.so"],
                           "dependencies": []}

        def rebuilt_programs(drift, recorded, label):
            corpus = Path(self.tmp) / f"mod-{label}"
            rpr.write_jsonl(corpus / "runs.jsonl", [group(), head()])
            rpr.write_jsonl(corpus / "pairs.jsonl", [pair(drift=drift)])
            rpr.write_jsonl(corpus / "tests" / "g1.jsonl.gz", [t("ta")])
            link = dict(self.link)
            if recorded:
                link["test/plug.so"] = {"objects": [], "members": {"core/liba.a": ["b.cpp.o"]}}
            cache = corpus / "cache" / "record-v8"
            cache.mkdir(parents=True)
            for rid, rec in (("p1", {"link": None, "executables": None, "binaries": None}),
                             ("g1", {"link": link, "executables": {"ta": "test/group-a"}, "binaries": None})):
                with gzip.open(cache / f"{rid}.json.gz", "wt") as fh:
                    json.dump({"targets": targets, **rec}, fh)
            rrc.annotate_source_keys(corpus, Path(self.tmp), self.index.graph, Path(self.root), Path(self.build),
                                     {}, None, mock.Mock())
            return next(rpr.read_jsonl(corpus / "pairs.jsonl"))["source_key"]["cmake-codemodel-recorded"][
                "spawnable_rebuilt"]
        self.assertIn("test/plug.so", rebuilt_programs(("core/b.cpp",), True, "member"))
        self.assertNotIn("test/plug.so", rebuilt_programs(("test/t.cpp",), True, "elsewhere"))
        # Control: the same drift with the module's link unrecorded fails closed.
        self.assertIn("test/plug.so", rebuilt_programs(("test/t.cpp",), False, "unrecorded"))

    def test_commit_bound_executables_are_learned_from_same_tree_pairs(self):
        import gzip
        corpus = Path(self.tmp) / "learn"
        g2 = group(run_id="g2", group_sha="m2", checkout_sha="m2")
        rpr.write_jsonl(corpus / "runs.jsonl", [group(), g2, head()])
        same = pair(drift=())
        moved = dict(pair(drift=("test/t.cpp",)), group_run_id="g2")
        rpr.write_jsonl(corpus / "pairs.jsonl", [same, moved])
        rpr.write_jsonl(corpus / "tests" / "g1.jsonl.gz", [t("ta")])
        rpr.write_jsonl(corpus / "tests" / "g2.jsonl.gz", [t("ta"), t("tb")])
        targets = {"x": {"digest": "d", "type": "EXECUTABLE", "artifacts": ["<build>/test/group-a"], "dependencies": []},
                   "y": {"digest": "e", "type": "EXECUTABLE", "artifacts": ["<build>/test/group-b"], "dependencies": []}}
        cache = corpus / "cache" / "record-v8"
        cache.mkdir(parents=True)
        recs = {"p1": {"binaries": {"test/group-a": "1", "test/group-b": "2"}, "link": None, "executables": None},
                "g1": {"binaries": {"test/group-a": "1", "test/group-b": "2-stamped"}, "link": self.link,
                       "executables": {"ta": "test/group-a"}},
                "g2": {"binaries": {"test/group-a": "1x", "test/group-b": "2-stamped-again"}, "link": self.link,
                       "executables": {"ta": "test/group-a", "tb": "test/group-b"}}}
        for run_id, rec in recs.items():
            with gzip.open(cache / f"{run_id}.json.gz", "wt") as fh:
                json.dump({"targets": targets, **rec}, fh)
        result = rrc.annotate_source_keys(corpus, Path(self.tmp), self.index.graph, Path(self.root), Path(self.build),
                                          {}, None, mock.Mock())
        self.assertEqual(result["commit_bound_executables"], ["test/group-b"])
        # g1 checked out the same tree: group-b is rebuilt (commit-bound) and
        # its bytes did change, so nothing was over-approximated there; g2's
        # group-a changed and was rebuilt too.
        over = {p["group_run_id"]: p["source_key"]["cmake-codemodel-recorded"]["rebuilt_identical_binaries"]
                for p in rpr.read_jsonl(corpus / "pairs.jsonl")}
        self.assertEqual(over, {"g1": 0, "g2": 0})
        keys = {p["group_run_id"]: p["source_key"] for p in rpr.read_jsonl(corpus / "pairs.jsonl")}
        self.assertIn("tb", keys["g2"]["cmake-codemodel-recorded"]["run"])
        self.assertEqual(keys["g2"]["cmake-codemodel-recorded"]["unreached_changed_binaries"], [])

    def annotate_v2(self, drift, head_schema, group_schema, declared=("test/group-c",), headers="ninja-deps",
                    legacy=False, legacy_propagation=False):
        """One pair whose head and group records carry the given codemodel
        schemas; the group declares `declared` commit-bound."""
        import gzip
        corpus = Path(self.tmp) / f"v2-{head_schema}-{group_schema}-{headers}-{legacy}-{legacy_propagation}-{len(drift)}"
        rpr.write_jsonl(corpus / "runs.jsonl", [group(), head()])
        rpr.write_jsonl(corpus / "pairs.jsonl", [pair(drift=drift)])
        rpr.write_jsonl(corpus / "tests" / "g1.jsonl.gz", [t("ta"), t("tb"), t("tc")])
        targets = {n: {"digest": "d", "type": "EXECUTABLE", "artifacts": [f"<build>/test/{n}"], "dependencies": []}
                   for n in ("group-a", "group-b", "group-c")}
        cache = corpus / "cache" / "record-v8"
        cache.mkdir(parents=True)
        common = {"targets": targets, "binaries": None, "generated_headers": headers}
        recs = {"p1": {**common, "link": None, "executables": None, "digest_schema": head_schema,
                       "declared_commit_bound": None},
                "g1": {**common, "link": self.link, "digest_schema": group_schema,
                       "executables": {"ta": "test/group-a", "tb": "test/group-b", "tc": "test/group-c"},
                       "declared_commit_bound": list(declared)}}
        for run_id, rec in recs.items():
            with gzip.open(cache / f"{run_id}.json.gz", "wt") as fh:
                json.dump(rec, fh)
        result = rrc.annotate_source_keys(corpus, Path(self.tmp), self.index.graph, Path(self.root), Path(self.build),
                                          {}, None, mock.Mock(), legacy, legacy_propagation)
        self.last_source_key = next(rpr.read_jsonl(corpus / "pairs.jsonl"))["source_key"]
        keys = self.last_source_key["cmake-codemodel-recorded"]
        return result, keys

    def test_annotate_marks_which_pairs_are_content_keyed(self):
        v1, v2 = "pulp-codemodel-digest/v1", "pulp-codemodel-digest/v2"
        self.annotate_v2(("docs/a.md",), v2, v2)
        self.assertIs(self.last_source_key["content_keyed"], True)
        self.annotate_v2(("docs/b.md", "docs/c.md"), v1, v2)
        self.assertIs(self.last_source_key["content_keyed"], False)

    def test_content_keyed_pairs_propagate_only_along_link_edges(self):
        v1, v2 = "pulp-codemodel-digest/v1", "pulp-codemodel-digest/v2"
        seen, given = [], []
        real, real_classify = rrc.codemodel_rekeyed, rrc.classify_source_keys

        def spy(*args, **kw):
            out = real(*args, **kw)
            seen.append((kw.get("link_edges_only", False), out))
            return out

        def classify_spy(*args, **kw):
            given.append(args[7])
            return real_classify(*args, **kw)
        for head_schema, legacy_propagation, expect in ((v2, False, True), (v2, True, False), (v1, False, False)):
            seen.clear(), given.clear()
            with mock.patch.object(rrc, "codemodel_rekeyed", spy), \
                    mock.patch.object(rrc, "classify_source_keys", classify_spy):
                self.annotate_v2(("docs/a.md",), head_schema, v2, legacy_propagation=legacy_propagation)
            recorded = seen[1:]  # the first call is the graph-path variant, which has no link record
            self.assertTrue(recorded and all(x is expect for x, _ in recorded), (head_schema, legacy_propagation))
            self.assertIs(given[1], recorded[0][1])  # the recorded variants read the link-aware re-key

    def test_content_keyed_records_retire_the_root_cmakelists_rule(self):
        v2 = "pulp-codemodel-digest/v2"
        result, keys = self.annotate_v2(("CMakeLists.txt",), v2, v2)
        self.assertEqual(result["pairs_content_keyed"], 1)
        self.assertEqual(keys["run"], ["tc"])                 # only the declared commit-bound one
        self.assertEqual(keys["executables_rebuilt"], 1)

    def test_v1_mixed_and_unkeyed_records_keep_the_blunt_rules(self):
        v1, v2 = "pulp-codemodel-digest/v1", "pulp-codemodel-digest/v2"
        for head_schema, group_schema, headers, legacy in ((v1, v1, None, False), (v1, v2, "ninja-deps", False),
                                                           (v2, v2, "unavailable", False), (v2, v2, "ninja-deps", True)):
            result, keys = self.annotate_v2(("CMakeLists.txt",), head_schema, group_schema, headers=headers,
                                            legacy=legacy)
            self.assertEqual(result["pairs_content_keyed"], 0, (head_schema, group_schema, headers, legacy))
            self.assertEqual(set(keys["run"]), {"ta", "tb", "tc"}, (head_schema, group_schema, headers, legacy))

    def test_declared_commit_bound_replaces_the_learned_set(self):
        v2 = "pulp-codemodel-digest/v2"
        _, keys = self.annotate_v2(("docs/a.md",), v2, v2, declared=("test/group-b",))
        self.assertEqual(keys["run"], ["tb"])

    def record_from(self, files: dict) -> dict:
        buf = io.BytesIO()
        with zipfile.ZipFile(buf, "w") as zf:
            # Every real record carries its host; the reader refuses one without.
            for name, body in {"job.json": json.dumps({"platform": "darwin-arm64"}), **files}.items():
                zf.writestr(name, body)
        gh = mock.Mock()
        gh.repository = "o/r"
        gh.json.return_value = {"artifacts": [{"name": "reuse-record-macos", "archive_download_url": "u"}]}
        resp = mock.MagicMock()
        resp.__enter__.return_value.read.return_value = buf.getvalue()
        gh._request.return_value = resp
        c = rrc.Collector.__new__(rrc.Collector)
        c.cache, c.gh = Path(self.tmp) / f"rec-{len(files)}-{id(files)}", gh
        return c.reuse_record("6")

    def test_the_record_reads_commit_bound_from_tests_and_the_codemodel(self):
        model = {"schema": "pulp-codemodel-digest/v2", "generated_headers": "ninja-deps",
                 "commit_bound_declared": ["stamp"],
                 "targets": {"z": {"type": "EXECUTABLE", "artifacts": ["<build>/test/z"], "commit_bound": True},
                             "y": {"type": "EXECUTABLE", "artifacts": ["<build>/test/y"], "commit_bound": False},
                             # A plugin bundle declared commit-bound: its marker embeds the build nonce.
                             "plug": {"type": "MODULE_LIBRARY", "artifacts": ["<build>/AU/P.component/Contents/MacOS/P"],
                                      "commit_bound": True}}}
        rows = [{"test_id": "x case", "executable": "<build>/test/x", "commit_bound": True},
                {"test_id": "y", "executable": "<build>/test/y", "commit_bound": False}]
        rec = self.record_from({"codemodel-abc.json": json.dumps(model),
                                "tests.jsonl": "\n".join(json.dumps(r) for r in rows)})
        self.assertEqual(rec["declared_commit_bound"], ["AU/P.component/Contents/MacOS/P", "test/x", "test/z"])
        self.assertTrue(rrc.content_keyed(rec))
        self.assertFalse(rrc.content_keyed(dict(rec, generated_headers="unavailable")))

    def test_an_undeclared_build_or_a_null_verdict_declares_nothing(self):
        model = {"schema": "pulp-codemodel-digest/v2", "generated_headers": "ninja-deps", "targets": {}}
        unavailable = dict(model, commit_bound_declared="unavailable")
        row = json.dumps({"test_id": "x", "executable": "<build>/test/x", "commit_bound": True})
        self.assertIsNone(self.record_from({"codemodel-a.json": json.dumps(unavailable),
                                            "tests.jsonl": row})["declared_commit_bound"])
        null_row = json.dumps({"test_id": "x", "executable": "<build>/test/x", "commit_bound": None})
        self.assertIsNone(self.record_from({"codemodel-a.json": json.dumps(dict(model, commit_bound_declared=[])),
                                            "tests.jsonl": null_row, "job.json": "{}"})["declared_commit_bound"])

    def test_the_record_expands_link_members_and_test_executables(self):
        buf = io.BytesIO()
        with zipfile.ZipFile(buf, "w") as zf:
            zf.writestr("job.json", json.dumps({"platform": "darwin-arm64"}))
            zf.writestr("link-members-abc.json", json.dumps({
                "schema": "pulp-link-members/v1",
                "members": {"<build>/core/liba.a": ["a.cpp.o", "b.cpp.o"]},
                "executables": {"<build>/test/x": {"objects": ["<build>/test/CMakeFiles/x.dir/t.cpp.o"],
                                                   "archives": {"<build>/core/liba.a": {"members": [1], "whole": False}}},
                                "<build>/test/y": {"objects": [],
                                                   "archives": {"<build>/core/liba.a": {"members": [], "whole": True}}}}}))
            zf.writestr("tests.jsonl", json.dumps({"test_id": "t1", "executable": "<build>/test/x"}) + "\n")
        gh = mock.Mock()
        gh.repository = "o/r"
        gh.json.return_value = {"artifacts": [{"name": "reuse-record-macos", "archive_download_url": "u"}]}
        resp = mock.MagicMock()
        resp.__enter__.return_value.read.return_value = buf.getvalue()
        gh._request.return_value = resp
        c = rrc.Collector.__new__(rrc.Collector)
        c.cache, c.gh = Path(self.tmp), gh
        rec = c.reuse_record("5")
        self.assertIsNone(rec["targets"])
        self.assertEqual(rec["executables"], {"t1": "test/x"})
        self.assertEqual(rec["link"]["test/x"], {"objects": ["test/CMakeFiles/x.dir/t.cpp.o"], "members": {"core/liba.a": ["b.cpp.o"]}})
        self.assertEqual(rec["link"]["test/y"]["members"], {"core/liba.a": ["a.cpp.o", "b.cpp.o"]})

    def test_a_record_written_off_macos_is_no_record(self):
        # The gate's alias jobs upload a no-suite record under the macOS
        # artifact name from a Linux runner.
        model = json.dumps({"targets": {"t": {"digest": "d", "type": "EXECUTABLE"}}})
        files = [{"job.json": json.dumps(job), "codemodel-a.json": model} for job in (
            {"platform": "darwin-arm64"}, {"platform": "linux-x86_64"},
            {"runner_image": {"fields": {"os": "Darwin", "arch": "arm64"}}},
            {"runner_image": {"fields": {"os": "Linux", "arch": "x86_64"}}}, {})]
        got = [self.record_from(f)["targets"] is not None for f in files]
        self.assertEqual(got, [True, False, True, False, False])

    def test_a_link_record_the_reader_cannot_vouch_for_is_no_record(self):
        # An unknown schema, an unknown kind, shared libraries recorded without
        # the links that name them (before v4) or an unrecorded link all read as
        # "no link record", so every executable falls back to the blunt rules
        # instead of trusting part of the map.
        def links(schema="pulp-link-members/v3", kind="module", **extra):
            return json.dumps({"schema": schema, "members": {}, "unreadable": 0, **extra,
                               "executables": {"<build>/p.so": {"kind": kind, "objects": ["<build>/p.o"],
                                                                "archives": {}}}})
        # Held for the whole test: record_from keys its cache on id(files).
        files = [{"link-members-a.json": doc} for doc in (
            links(), links("pulp-link-members/v99"), links(None), links(kind="framework"),
            links(kind="shared"), links(unrecorded=1))]
        self.assertEqual(self.record_from(files[0])["link"], {"p.so": {"objects": ["p.o"], "members": {}}})
        for f in files[1:]:
            self.assertIsNone(self.record_from(f)["link"], f)

    def test_a_shared_library_loader_is_left_out_of_the_link_map(self):
        # v4 names who loads a build-produced shared library. The record stays
        # usable; the loader reads unrecorded and the library is no executable.
        doc = json.dumps({"schema": "pulp-link-members/v4", "members": {}, "unreadable": 0, "unrecorded": 0,
                          "executables": {
                              "<build>/libs.dylib": {"kind": "shared", "objects": ["<build>/s.o"], "archives": {}},
                              "<build>/loader": {"kind": "executable", "objects": ["<build>/l.o"], "archives": {},
                                                 "shared": ["<build>/libs.dylib"]},
                              "<build>/plain": {"kind": "executable", "objects": ["<build>/q.o"], "archives": {}}}})
        files = {"link-members-a.json": doc}
        self.assertEqual(self.record_from(files)["link"], {"plain": {"objects": ["q.o"], "members": {}}})


class SourceKeyPolicyTests(unittest.TestCase):
    def corpus(self, head_tests, run, rebuilt=1, total=4):
        p = pair()
        p["source_key"] = {"strict-data": {"run": run, "executables_total": total, "executables_rebuilt": rebuilt}}
        p["source_key_head_run_id"] = "p1"
        return rpr.Corpus([group(), head()], [p],
                          tests={"g1": [t("a", "fail", 2), t("b"), t("c")], "p1": head_tests})

    def test_skips_unchanged_tests_the_head_passed_first_time(self):
        c = self.corpus([t("a"), t("b"), t("c", "pass", 2)], run=[])
        result = rpr.score(c, "source-key")
        self.assertEqual(result["false_skips"], 1)          # a: unchanged, passed on the head, failed here
        self.assertEqual(result["skipped_test_seconds"], 20.0)  # c passed only on retry: not evidence
        self.assertEqual(result["build_skipped_pooled"], 0.75)

    def test_a_test_in_the_run_set_or_absent_from_the_head_runs(self):
        result = rpr.score(self.corpus([t("b")], run=["b"]), "source-key")
        self.assertEqual((result["false_skips"], result["skipped_test_seconds"]), (0, 0.0))

    def test_no_reconstructed_key_is_unevaluable(self):
        c = rpr.Corpus([group(), head()], [pair()], tests={"g1": [t("a", "fail", 2)]})
        result = rpr.score(c, "source-key")
        self.assertEqual((result["evaluable_pairs"], result["false_skips"]), (0, 0))


class RecordCoverageTests(unittest.TestCase):
    def test_executed_jobs_without_a_record_are_named_and_cancelled_ones_are_not(self):
        rec = "Record per-test results for reuse replay (macOS)"
        ran = [{"name": "Build", "conclusion": "success"}, {"name": "Test (non-Windows)", "conclusion": "failure"},
               {"name": rec, "conclusion": "success"}]
        lost = [{"name": "Build", "conclusion": None}, {"name": "Test (non-Windows)", "conclusion": None},
                {"name": rec, "conclusion": None}]
        lost_after_tests = [{"name": "Build", "conclusion": "success"},
                            {"name": "Test fast deterministic tier (pull request head)", "conclusion": "success"},
                            {"name": "Test (non-Windows)", "conclusion": None}, {"name": rec, "conclusion": None}]
        jobs = {
            1: [{"id": 11, "name": "macos", "runner_name": "gate-vm", "conclusion": "success", "steps": ran}],
            2: [{"id": 12, "name": "macos", "runner_name": "gate-vm", "conclusion": "failure", "steps": ran}],
            3: [{"id": 13, "name": "macos", "runner_name": None, "conclusion": "cancelled", "steps": []}],
            4: [{"id": 14, "name": "macos", "runner_name": "gate-vm", "conclusion": "success", "steps": ran}],
            5: [{"id": 15, "name": "macos", "runner_name": "gate-vm", "conclusion": "success", "steps": ran}],
            6: [{"id": 16, "name": "macos", "runner_name": "gate-vm", "conclusion": "failure", "steps": lost}],
            7: [{"id": 17, "name": "macos", "runner_name": "gate-vm", "conclusion": "failure",
                 "steps": lost_after_tests}],
        }
        artifacts = {1: ["reuse-record-macos"], 2: ["ctest-logs-macos"], 3: [], 4: ["reuse-record-macos-attempt-2"],
                     5: [], 6: [], 7: []}
        c = rrc.Collector.__new__(rrc.Collector)
        c.jobs = lambda run_id: jobs[run_id]
        gh = mock.Mock()
        gh.repository = "o/r"
        gh.json.side_effect = lambda path: {"artifacts": [{"name": n} for n in artifacts[int(path.split("/runs/")[1].split("/")[0])]]}
        with tempfile.TemporaryDirectory() as tmp:
            c.cache, c.gh = Path(tmp), gh
            runs = [{"id": i, "status": "completed", "event": "pull_request", "created_at": "2026-10-02T12:00:00Z"}
                    for i in (1, 2, 3, 4, 6, 7)]
            runs.append({"id": 5, "status": "completed", "event": "merge_group", "created_at": "2026-09-30T12:00:00Z"})
            cov = c.record_coverage(runs)
        self.assertEqual((cov["executed_jobs"], cov["without_record"]), (3, 1))  # run 5 predates recording
        self.assertEqual([m["run_id"] for m in cov["runs_without_record"]], ["2"])
        # runner lost before the record step, whether or not a test step ran first
        self.assertEqual([m["run_id"] for m in cov["interrupted"]], ["6", "7"])


class ScriptInputsTests(unittest.TestCase):
    def test_a_checkout_missing_locally_is_read_through_the_api(self):
        doc = {"tests": {"t": {"inputs": ["tools/x/"]}}}
        calls = []

        def request(url, accept):
            calls.append(url)
            if "ref=" + "b" * 40 in url:
                raise urllib.error.HTTPError(url, 404, "nf", {}, None)
            resp = mock.MagicMock()
            resp.__enter__.return_value.read.return_value = json.dumps(doc).encode()
            return resp
        c = rrc.Collector.__new__(rrc.Collector)
        c._git = lambda *a, **k: subprocess.CompletedProcess(a, 128, "", "fatal: bad object")
        gh = mock.Mock()
        gh.repository, gh._request = "o/r", request
        with tempfile.TemporaryDirectory() as tmp:
            c.cache, c.gh = Path(tmp), gh
            self.assertEqual(c.input_list_at("a" * 40), {"tools/x"})
            self.assertEqual(c.script_inputs_at("a" * 40), doc)  # cached, no second request
            self.assertIsNone(c.script_inputs_at("b" * 40))       # absent at that commit
            self.assertEqual(len(calls), 2)
            self.assertTrue(all("test/ctest_script_inputs.json" in u for u in calls))
            c.gh = None
            self.assertIsNone(c.script_inputs_at("c" * 40))       # offline: unread, not guessed

    def test_a_failed_fetch_is_unread_and_retried_next_time(self):
        attempts = []

        def request(url, accept):
            attempts.append(url)
            raise urllib.error.HTTPError(url, 502, "bad gateway", {}, None)
        c = rrc.Collector.__new__(rrc.Collector)
        c._git = lambda *a, **k: subprocess.CompletedProcess(a, 128, "", "fatal: bad object")
        gh = mock.Mock()
        gh.repository, gh._request = "o/r", request
        with tempfile.TemporaryDirectory() as tmp:
            c.cache, c.gh = Path(tmp), gh
            self.assertIsNone(c.script_inputs_at("d" * 40))
            self.assertIsNone(c.input_list_at("d" * 40))
            self.assertEqual(len(attempts), 2)                    # the failure was not cached
            self.assertFalse((Path(tmp) / "script-inputs" / f"{'d' * 40}.json.gz").exists())


class RunListingTests(unittest.TestCase):
    def collector(self, tmp, pages, totals=None):
        # Each response states a total_count: the given one, or by default
        # the page's own length (every listing here is one page unless the
        # test says otherwise).
        c = rrc.Collector.__new__(rrc.Collector)
        c.cache = Path(tmp)
        c.listing_shortfalls = []
        calls = []
        gh = mock.Mock()
        gh.repository = "o/r"

        def json_(path):
            calls.append(path)
            batch = pages.pop(0) if pages else []
            total = totals.pop(0) if totals else len(batch)
            return {"workflow_runs": batch} | ({} if total is None else {"total_count": total})
        gh.json = json_
        c.gh = gh
        return c, calls

    def listed(self, day, run_id=1):
        return {"id": run_id, "head_sha": "s", "head_branch": "b", "created_at": f"{day}T12:00:00Z", "updated_at": None,
                "status": "completed", "conclusion": "success", "event": "pull_request", "run_attempt": 1, "path": "p"}

    def listing(self, tmp, day, pages, totals=None):
        c, calls = self.collector(tmp, pages, totals)
        start = dt.datetime.fromisoformat(day + "T00:00:00+00:00")
        runs = c.list_runs("pull_request", start, start + dt.timedelta(hours=23))
        return runs, calls, (Path(tmp) / "runs" / f"pull_request-{day}.json.gz").exists()

    def test_a_day_is_cached_only_once_it_is_two_days_old(self):
        today = dt.datetime.now(dt.timezone.utc).date()
        for age, kept in ((0, False), (1, False), (2, True), (5, True)):
            day = (today - dt.timedelta(days=age)).isoformat()
            with tempfile.TemporaryDirectory() as tmp:
                runs, _, cached = self.listing(tmp, day, [[self.listed(day)]])
                self.assertEqual(len(runs), 1, age)
                self.assertEqual(cached, kept, age)

    def test_an_empty_listing_is_never_cached_and_is_asked_again(self):
        today = dt.datetime.now(dt.timezone.utc).date()
        for age in (0, 5):
            day = (today - dt.timedelta(days=age)).isoformat()
            with tempfile.TemporaryDirectory() as tmp:
                runs, calls, cached = self.listing(tmp, day, [[], []])
                self.assertEqual((runs, cached, len(calls)), ([], False, 2), age)   # asked twice, kept nothing
                runs, calls, _ = self.listing(tmp, day, [[self.listed(day)]])
                self.assertEqual((len(runs), len(calls)), (1, 1), age)             # the next call fetches again

    def test_a_cached_empty_day_is_asked_again(self):
        old = (dt.datetime.now(dt.timezone.utc) - dt.timedelta(days=5)).date().isoformat()
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "runs" / f"pull_request-{old}.json.gz"
            path.parent.mkdir(parents=True)
            with gzip.open(path, "wt") as fh:
                json.dump([], fh)                      # what a bad afternoon left behind
            c, calls = self.collector(tmp, [[self.listed(old)]])
            start = dt.datetime.fromisoformat(old + "T00:00:00+00:00")
            runs = c.list_runs("pull_request", start, start + dt.timedelta(hours=23))
            self.assertEqual(len(runs), 1)
            self.assertEqual(len(calls), 1)

    def old_day(self):
        return (dt.datetime.now(dt.timezone.utc) - dt.timedelta(days=5)).date().isoformat()

    def test_a_listing_short_of_its_total_count_is_asked_again_then_fails_loudly(self):
        day = self.old_day()
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaises(rrc.ListingShort) as caught:
                self.listing(tmp, day, [[self.listed(day)], [self.listed(day)]], totals=[2, 2])
            self.assertIn(f"pull_request runs created {day}: listed 1 of total_count 2", str(caught.exception))
            self.assertFalse((Path(tmp) / "runs" / f"pull_request-{day}.json.gz").exists())

    def test_a_short_listing_that_is_whole_when_asked_again_is_used_and_recorded(self):
        day = self.old_day()
        with tempfile.TemporaryDirectory() as tmp:
            whole = [self.listed(day, 1), self.listed(day, 2)]
            c, calls = self.collector(tmp, [[self.listed(day)], whole], [2, 2])
            start = dt.datetime.fromisoformat(day + "T00:00:00+00:00")
            runs = c.list_runs("pull_request", start, start + dt.timedelta(hours=23))
            cached = (Path(tmp) / "runs" / f"pull_request-{day}.json.gz").exists()
            self.assertEqual(([r["id"] for r in runs], len(calls), cached), ([1, 2], 2, True))
            self.assertEqual(c.listing_shortfalls, [{"event": "pull_request", "day": day, "listed": 1,
                                                     "total_count": 2, "page": 1,
                                                     "whole_when_asked_again": True}])

    def test_a_truncated_later_page_fails(self):
        day = self.old_day()
        full = [self.listed(day, n) for n in range(100)]
        with tempfile.TemporaryDirectory() as tmp:
            runs, calls, _ = self.listing(tmp, day, [full, [self.listed(day, 100)]], totals=[101, 101])
            self.assertEqual((len(runs), len(calls)), (101, 2))
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaises(rrc.ListingShort) as caught:
                self.listing(tmp, day, [full, [], full, []], totals=[101, 101, 101, 101])
            self.assertIn("listed 100 of total_count 101 after page 2", str(caught.exception))

    def test_a_repeated_run_does_not_count_twice(self):
        # A run created while the pages are read shifts the next page by one,
        # so its first row repeats; repeats must not make up a shortfall.
        day = self.old_day()
        full = [self.listed(day, n) for n in range(100)]
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaises(rrc.ListingShort):
                self.listing(tmp, day, [full, [self.listed(day, 99)], full, [self.listed(day, 99)]],
                             totals=[101, 101, 101, 101])

    def test_a_response_without_a_total_count_fails(self):
        day = self.old_day()
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaises(rrc.ListingShort):
                self.listing(tmp, day, [[self.listed(day)], [self.listed(day)]], totals=[None, None])

    def test_the_cli_reports_a_recovered_shortfall(self):
        manifest = {"merge_groups": 1, "pairs_with_head_run": 1, "record_coverage": {},
                    "listing_shortfalls": [{"event": "pull_request", "day": "2026-10-05", "listed": 1,
                                            "total_count": 2, "page": 1, "whole_when_asked_again": True}]}
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.object(rrc, "GitHub"), \
                mock.patch.object(rrc.Collector, "collect", return_value=manifest), \
                mock.patch("sys.stdout", new_callable=io.StringIO), \
                mock.patch("sys.stderr", new_callable=io.StringIO) as stderr:
            code = rpr.main(["collect", "--since", "2026-10-05", "--out", str(Path(tmp) / "c")])
        self.assertEqual(code, 0)
        self.assertIn("instrument event: pull_request runs created 2026-10-05 listed 1 of total_count 2",
                      stderr.getvalue())

    def test_the_cli_exits_non_zero_naming_the_day(self):
        err = rrc.ListingShort("pull_request", "2026-10-05", 1, 2, 1)
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.object(rrc, "GitHub"), \
                mock.patch.object(rrc.Collector, "collect", side_effect=err), \
                mock.patch("sys.stderr", new_callable=io.StringIO) as stderr:
            code = rpr.main(["collect", "--since", "2026-10-05", "--out", str(Path(tmp) / "c")])
        self.assertEqual(code, 1)
        self.assertIn("LISTING SHORT: pull_request runs created 2026-10-05: listed 1 of total_count 2",
                      stderr.getvalue())


class GraftTests(unittest.TestCase):
    def test_parents_are_read_through_shallow_grafts(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            git = ["git", "-C", str(repo), "-c", "user.name=t", "-c", "user.email=t@t", "-c", "commit.gpgsign=false"]
            subprocess.run(["git", "init", "-q", str(repo)], check=True)
            for n in ("a", "b"):
                (repo / n).write_text(n, encoding="utf-8")
                subprocess.run(git + ["add", n], check=True)
                subprocess.run(git + ["commit", "-q", "-m", n], check=True)
            head_sha, parent_sha = subprocess.run(git + ["rev-parse", "HEAD", "HEAD~1"], check=True,
                                                  capture_output=True, text=True, encoding="utf-8").stdout.split()
            (repo / ".git" / "shallow").write_text(head_sha + "\n", encoding="utf-8")
            # The control is plain git, so an ambient GIT_SHALLOW_FILE (the
            # collector's own override, often exported while replaying) must
            # not reach it.
            plain = {k: v for k, v in os.environ.items() if k != "GIT_SHALLOW_FILE"}
            grafted = subprocess.run(git + ["log", "-1", "--format=%P", head_sha], capture_output=True, text=True,
                                     env=plain, encoding="utf-8")
            self.assertEqual(grafted.stdout.strip(), "", "control: the graft hides the parent from plain git")
            c = rrc.Collector.__new__(rrc.Collector)
            c.repo, c.cache = repo, Path(tmp) / "cache"
            self.assertEqual(c._read_commits([head_sha])[head_sha]["parents"], [parent_sha])


def inputs_doc(entries: dict[str, dict], scanned: list[str]) -> dict:
    """A script-input list whose spawn and data scans covered `scanned`, with
    enough declared readers the data scan detected to be trusted."""
    readers = {f"reader-{i}": {"data": "declared", "inputs": ["x"], "detected_sources": ["s.cpp"]} for i in range(20)}
    return {"executables_scanned_for": ["spawns", "data"], "executables_scanned": [*scanned, *readers],
            "executables": {**readers, **entries}}


class BinaryIdentityTests(unittest.TestCase):
    """reuse_identity: what each test's identity covers, and the policy over it."""

    TARGETS = {
        "pulp-test-cli": {"type": "EXECUTABLE", "artifacts": ["<build>/test/pulp-test-cli"],
                          "dependencies": ["pulp-cli", "pulp-core"]},
        "pulp-cli": {"type": "EXECUTABLE", "artifacts": ["<build>/tools/cli/pulp-cpp"], "dependencies": []},
        "pulp-core": {"type": "STATIC_LIBRARY", "artifacts": ["<build>/core/libpulp-core.a"], "dependencies": []},
        "pulp-test-host": {"type": "EXECUTABLE", "artifacts": ["<build>/test/pulp-test-host"],
                           "dependencies": ["fixture-plugin"]},
        "fixture-plugin": {"type": "MODULE_LIBRARY", "artifacts": ["<build>/test/fixture.clap"], "dependencies": []},
        "pulp-test-rust": {"type": "EXECUTABLE", "artifacts": ["<build>/test/pulp-test-rust"],
                           "dependencies": ["pulp-rust-cli"]},
        "pulp-rust-cli": {"type": "UTILITY", "artifacts": [], "dependencies": []},
        "pulp-test-unit": {"type": "EXECUTABLE", "artifacts": ["<build>/test/pulp-test-unit"], "dependencies": []},
        "pulp-test-platform-popup-window": {"type": "EXECUTABLE",
                                            "artifacts": ["<build>/test/pulp-test-platform-popup-window"],
                                            "dependencies": []},
    }
    EXES = {"cli create": "test/pulp-test-cli", "host loads": "test/pulp-test-host", "rust": "test/pulp-test-rust",
            "unit": "test/pulp-test-unit", "popup": "test/pulp-test-platform-popup-window",
            "reads data": "test/pulp-test-unit", "script": "/usr/bin/python3"}
    BINARIES = {"test/pulp-test-cli": "c1", "tools/cli/pulp-cpp": "cpp1", "test/pulp-test-host": "h1",
                "test/fixture.clap": "clap1", "test/pulp-test-rust": "r1", "test/pulp-test-unit": "u1",
                "test/pulp-test-platform-popup-window": "w1"}
    REGS = {name: {"command": [f"${{CMAKE_BINARY_DIR}}/{exe}", name], "properties": {"SKIP_RETURN_CODE": 4}}
            for name, exe in EXES.items()}
    DOC = inputs_doc({"pulp-test-cli": {"data": "declared", "inputs": ["tools/templates"], "spawns": "declared",
                                        "runtime_targets": ["pulp-cli"], "detected_sources": ["t.cpp"]}},
                     ["pulp-test-cli", "pulp-test-host", "pulp-test-rust", "pulp-test-unit",
                      "pulp-test-platform-popup-window"])
    BLOBS = {"tools/templates/gain/a.txt": "blob1", "README.md": "blob2"}

    def ids(self, binaries=None, regs=None, doc=None, blobs=None, targets=None, undeclared=None):
        import reuse_identity
        record = {"targets": self.TARGETS if targets is None else targets, "executables": self.EXES,
                  "binaries": {**self.BINARIES, **(binaries or {})}}
        extra = {} if undeclared is None else {"undeclared": undeclared}
        return reuse_identity.test_identities(record, self.REGS if regs is None else regs,
                                              self.DOC if doc is None else doc, self.BLOBS if blobs is None else blobs,
                                              **extra)

    def test_an_undeclared_reader_always_runs(self):
        self.assertIsNotNone(self.ids()["cli create"]["products"])
        self.assertIsNone(self.ids(undeclared={"pulp-test-cli"})["cli create"]["products"])
        self.assertIsNotNone(self.ids(undeclared={"pulp-test-cli"})["unit"]["products"])

    def test_every_listed_undeclared_reader_is_unknown_by_default(self):
        import reuse_identity
        names = sorted(reuse_identity.UNDECLARED_READ_EXECUTABLES)
        self.assertIn("pulp-test-cli-create-shellout", names)
        self.assertIn("pulp-wgsl-validate", names)
        targets = {n: {"type": "EXECUTABLE", "artifacts": [f"<build>/test/{n}"], "dependencies": []} for n in names}
        record = {"targets": targets, "executables": {n: f"test/{n}" for n in names},
                  "binaries": {f"test/{n}": "b" for n in names}}
        doc = inputs_doc({}, names)
        listed = reuse_identity.test_identities(record, {}, doc, self.BLOBS)
        self.assertEqual({n: listed[n]["products"] for n in names}, dict.fromkeys(names))
        control = reuse_identity.test_identities(record, {}, doc, self.BLOBS, undeclared=())
        self.assertTrue(all(control[n]["products"] is not None for n in names))   # keyed without the list

    def test_a_read_audit_report_names_its_undeclared_readers(self):
        import reuse_identity
        report = {"schema": "pulp-read-audit/v1",
                  "executables": {"pulp-test-a": {"findings": [{"kind": "read", "path": "x"}]},
                                  "pulp-test-b": {"findings": []}, "pulp-test-c": {}}}
        self.assertEqual(reuse_identity.undeclared_readers(report), {"pulp-test-a"})
        with self.assertRaises(ValueError):
            reuse_identity.undeclared_readers({"schema": "other", "executables": {}})

    def test_a_spawned_cli_changing_moves_the_products_but_not_the_executable(self):
        before, after = self.ids(), self.ids(binaries={"tools/cli/pulp-cpp": "cpp2"})
        self.assertEqual(before["cli create"]["exe"], after["cli create"]["exe"])
        self.assertNotEqual(before["cli create"]["products"], after["cli create"]["products"])
        self.assertIsNotNone(before["cli create"]["products"])
        self.assertEqual(before["unit"], after["unit"])     # nothing it runs moved

    def test_a_loaded_module_changing_moves_the_products(self):
        self.assertNotEqual(self.ids()["host loads"]["products"],
                            self.ids(binaries={"test/fixture.clap": "clap2"})["host loads"]["products"])

    def test_products_without_recorded_bytes_are_unknown(self):
        self.assertIsNone(self.ids()["rust"]["products"])  # a UTILITY's product has no recorded bytes
        self.assertIsNone(self.ids(binaries={"tools/cli/pulp-cpp": None})["cli create"]["products"])
        self.assertIsNone(self.ids(targets={})["unit"]["products"])
        self.assertIsNone(self.ids()["script"]["exe"])

    def test_an_undeclared_spawn_or_unscanned_list_makes_products_unknown(self):
        doc = json.loads(json.dumps(self.DOC))
        doc["executables"]["pulp-test-cli"]["spawns"] = "undeclared"
        self.assertIsNone(self.ids(doc=doc)["cli create"]["products"])
        self.assertIsNone(self.ids(doc={})["unit"]["products"])

    def test_a_declared_runtime_target_is_a_product_even_without_a_codemodel_edge(self):
        targets = json.loads(json.dumps(self.TARGETS))
        targets["pulp-test-cli"]["dependencies"] = ["pulp-core"]
        before = self.ids(targets=targets)["cli create"]["products"]
        after = self.ids(targets=targets, binaries={"tools/cli/pulp-cpp": "cpp2"})["cli create"]["products"]
        self.assertNotEqual(before, after)

    def test_data_covers_declared_inputs_only(self):
        base = self.ids()["cli create"]["data"]
        self.assertNotEqual(base, self.ids(blobs={**self.BLOBS, "tools/templates/gain/a.txt": "blob9"})["cli create"]["data"])
        self.assertEqual(base, self.ids(blobs={**self.BLOBS, "README.md": "blob9"})["cli create"]["data"])
        self.assertIsNotNone(self.ids()["unit"]["data"])   # scanned, reads nothing
        doc = json.loads(json.dumps(self.DOC))
        doc["executables"]["pulp-test-cli"]["data"] = "whole_checkout"
        self.assertIsNone(self.ids(doc=doc)["cli create"]["data"])

    def test_the_registration_is_part_of_the_identity(self):
        regs = json.loads(json.dumps(self.REGS))
        regs["unit"]["properties"]["TIMEOUT"] = 30
        self.assertNotEqual(self.ids()["unit"]["registration"], self.ids(regs=regs)["unit"]["registration"])
        self.assertIsNone(self.ids(regs={})["unit"]["registration"])

    def test_environment_bound_classes(self):
        regs = json.loads(json.dumps(self.REGS))
        regs["unit"]["properties"]["RESOURCE_LOCK"] = ["pulp_native_menu_tracking"]
        regs["host loads"]["properties"]["LABELS"] = ["gpu"]
        ids = self.ids(regs=regs)
        self.assertEqual((ids["unit"]["env_bound"], ids["host loads"]["env_bound"], ids["popup"]["env_bound"],
                          ids["cli create"]["env_bound"]), (True, True, True, False))
        self.assertIsNone(self.ids(regs={})["unit"]["env_bound"])

    def test_the_policy_reruns_a_cli_test_whose_spawned_cli_changed(self):
        """End to end over the real cli-create shape: the test executable's
        bytes are identical across the two groups, the CLI it drives is not."""
        base, group = self.ids(), self.ids(binaries={"tools/cli/pulp-cpp": "cpp2"})
        runs = [group_run("g10", "2026-12-06T10:00:00Z", "2026-12-06T11:30:00Z"),
                group_run("g11", "2026-12-06T12:00:00Z", "2026-12-06T13:00:00Z", failed=1)]
        tests = {"g10": [t("cli create", identity=base["cli create"]), t("unit", identity=base["unit"])],
                 "g11": [t("cli create", "fail", 2, identity=group["cli create"]), t("unit", identity=group["unit"])]}
        c = rpr.Corpus(runs, [{"pr": 11, "head_sha": "hg11", "group_run_id": "g11", "heads": []}], tests=tests)
        result = rpr.score(c, "binary-identity-manifest", {"min_sample": 1})
        self.assertEqual((result["false_skips"], result["hazard_reds"], result["skipped_test_seconds"]), (0, 0, 10.0))
        raw = rpr.score(c, "binary-identity-manifest", {"min_sample": 1, "identity_rules": ()})
        self.assertEqual(raw["false_skips"], 1)             # the executable's bytes alone would hide it

    def test_the_waterfall_adds_one_rule_per_row(self):
        doc = json.loads((SCENARIOS / "binary_identity_manifest.json").read_text(encoding="utf-8"))
        case = next(c for c in doc["cases"] if c["label"].startswith("an environment-bound"))
        c = rpr.Corpus(case["corpus"]["runs"], case["corpus"]["pairs"], tests=case["corpus"]["tests"])
        rows = rpr.identity_waterfall(c, {"min_sample": 1})
        self.assertEqual([r["rules"][-1] for r in rows], ["exe", *rpr.IDENTITY_RULES])
        self.assertEqual([r["false_skips"] for r in rows], [1, 1, 1, 1, 0, 0])
        self.assertIn("hazard reds", rpr.render_waterfall(rows))

    def test_a_disk_corpus_keeps_a_bounded_number_of_runs(self):
        with tempfile.TemporaryDirectory() as tmp:
            for i in range(5):
                rpr.write_jsonl(Path(tmp) / "tests" / f"r{i}.jsonl.gz", [t("x")])
            c = rpr.Corpus([], [], tests_dir=Path(tmp) / "tests")
            c.TESTS_CACHE_RUNS = 2
            for i in range(5):
                self.assertEqual(c.tests(f"r{i}")[0]["test_id"], "x")
            self.assertEqual(list(c._tests), ["r3", "r4"])
            self.assertEqual(c.tests("r0")[0]["test_id"], "x")   # evicted runs read again
            self.assertIsNone(c.tests("missing"))


def group_run(run_id: str, created: str, done: str, failed: int = 0) -> dict:
    return group(run_id=run_id, group_sha=f"m{run_id}", checkout_sha=f"m{run_id}", head_sha=f"h{run_id}",
                 checkout_parents=[f"b{run_id}", f"h{run_id}"], base_sha=f"b{run_id}", merge_tree=f"t{run_id}",
                 created_at=created, completed_at=done, ctest={"ran": True, "complete": True, "failed": failed})


if __name__ == "__main__":
    unittest.main()
