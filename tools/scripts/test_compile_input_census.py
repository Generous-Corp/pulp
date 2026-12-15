#!/usr/bin/env python3
"""Tests for compile_input_census.py: object-to-source mapping, the three
verdicts, the output contract, and an end-to-end run over a real git repo."""
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import compile_input_census as cic  # noqa: E402

OBJ_A = "<build>/core/x/CMakeFiles/pulp-x.dir/src/a.cpp.o"
OBJ_T = "<build>/test/CMakeFiles/pulp-test-x.dir/test_x.cpp.o"


def deps(objects: dict[str, list[str]], stale: tuple[str, ...] = ()) -> dict:
    headers = sorted({h for hs in objects.values() for h in hs})
    return {"schema": cic.DEPS_SCHEMA, "headers": headers, "stale": list(stale),
            "objects": {o: [headers.index(h) for h in hs] for o, hs in objects.items()}}


def record(sha: str, objects: dict[str, list[str]], targets: dict | None = None, stale=()) -> dict:
    targets = targets if targets is not None else {
        "pulp-x": {"compile": "c1", "generated": None}, "pulp-test-x": {"compile": "c2", "generated": "g"},
        "pulp-tool": {"compile": "c3", "generated": None}}
    return {"sha": sha, "codemodel": {"targets": targets}, "deps": deps(objects, stale)}


BLOBS = {"core/x/src/a.cpp": "a1", "core/x/include/x.hpp": "h1", "test/test_x.cpp": "t1"}
OBJECTS = {OBJ_A: ["<src>/core/x/include/x.hpp"], OBJ_T: ["<src>/core/x/include/x.hpp", "<build>/gen/v.h"]}


class ObjectMappingTest(unittest.TestCase):
    def test_target_and_source_follow_cmake_object_naming(self):
        self.assertEqual(cic.object_target(OBJ_A), "pulp-x")
        self.assertEqual(cic.object_source(OBJ_A, BLOBS.__contains__), ("core/x/src/a.cpp", ""))

    def test_a_parent_directory_spelled_with_underscores_resolves(self):
        obj = "<build>/test/CMakeFiles/t.dir/__/core/x/src/a.cpp.o"
        self.assertEqual(cic.object_source(obj, BLOBS.__contains__)[0], "core/x/src/a.cpp")

    def test_a_binary_dir_that_differs_from_the_source_dir_still_resolves(self):
        # Three levels up from a binary dir only two deep: the source dir is elsewhere.
        obj = "<build>/integrations/vt/CMakeFiles/t.dir/__/__/__/test/test_x.cpp.o"
        self.assertEqual(cic.object_source(obj, BLOBS.__contains__)[0], "test/test_x.cpp")

    def test_fetchcontent_generated_and_ambiguous_sources_are_never_mapped(self):
        tracked = {"z/src/m.cpp", "src/m.cpp"}.__contains__
        self.assertIsNone(cic.object_source("<build>/_deps/z-build/CMakeFiles/z.dir/z.c.o", tracked)[0])
        self.assertIsNone(cic.object_source(
            "<build>/CMakeFiles/m.dir/Users/admin/Library/Caches/Pulp/fetchcontent-src/m/m.c.o", tracked)[0])
        self.assertIn("not tracked", cic.object_source("<build>/gen/CMakeFiles/g.dir/marker.cpp.o", tracked)[1])
        self.assertEqual(cic.object_source("<build>/z/CMakeFiles/m.dir/__/__/src/m.cpp.o", tracked)[1],
                         "source path is ambiguous")


class VerdictTest(unittest.TestCase):
    def run_census(self, head_blobs: dict, head_objects=None, head_targets=None, stale=()):
        base = record("b" * 40, OBJECTS)
        head = record("h" * 40, head_objects or OBJECTS, head_targets, stale)
        return cic.census(base, head, BLOBS, head_blobs)

    def test_unchanged_inputs_are_same(self):
        out = self.run_census(dict(BLOBS))
        self.assertEqual((out["same"], out["changed"], out["unknown"]), (2, 0, 0))

    def test_a_source_edit_is_changed(self):
        out = self.run_census({**BLOBS, "test/test_x.cpp": "t2"})
        self.assertEqual(out["targets"]["pulp-test-x"]["verdict"], "changed")
        self.assertEqual(out["targets"]["pulp-test-x"]["changed_inputs"], ["test/test_x.cpp"])
        self.assertEqual(out["targets"]["pulp-x"]["verdict"], "same")

    def test_an_included_header_edit_reaches_every_object_that_read_it(self):
        out = self.run_census({**BLOBS, "core/x/include/x.hpp": "h2"})
        self.assertEqual({n: r["verdict"] for n, r in out["targets"].items()},
                         {"pulp-x": "changed", "pulp-test-x": "changed"})

    def test_a_flag_or_generated_header_change_is_changed(self):
        targets = {"pulp-x": {"compile": "c1-new", "generated": None},
                   "pulp-test-x": {"compile": "c2", "generated": "g-new"}}
        out = self.run_census(dict(BLOBS), head_targets=targets)
        self.assertEqual(out["targets"]["pulp-x"]["changed_parts"], ["compile"])
        self.assertEqual(out["targets"]["pulp-test-x"]["changed_parts"], ["generated"])

    def test_stale_or_one_sided_deps_are_unknown_never_same(self):
        out = self.run_census(dict(BLOBS), stale=(OBJ_A,))
        self.assertEqual(out["targets"]["pulp-x"]["verdict"], "unknown")
        extra = {**OBJECTS, "<build>/core/x/CMakeFiles/pulp-x.dir/src/b.cpp.o": []}
        out = self.run_census({**BLOBS, "core/x/src/b.cpp": "b1"}, head_objects=extra)
        self.assertEqual(out["targets"]["pulp-x"]["verdict"], "unknown")

    def test_a_target_compiled_only_in_the_base_build_is_unknown_not_omitted(self):
        base_only = {"pulp-gone": {"compile": "c9", "generated": None}}
        gone_obj = "<build>/core/g/CMakeFiles/pulp-gone.dir/src/g.cpp.o"
        base = record("b" * 40, {**OBJECTS, gone_obj: []}, {**record("x", {})["codemodel"]["targets"], **base_only})
        head = record("h" * 40, OBJECTS)
        out = cic.census(base, head, {**BLOBS, "core/g/src/g.cpp": "g1"}, dict(BLOBS))
        self.assertEqual(out["targets"]["pulp-gone"]["verdict"], "unknown")
        self.assertEqual(out["targets_compiled"], 3)

    def test_a_source_tracked_at_only_one_commit_is_unknown_not_changed(self):
        extra = {**OBJECTS, "<build>/core/x/CMakeFiles/pulp-x.dir/src/b.cpp.o": []}
        out = cic.census(record("b" * 40, extra), record("h" * 40, extra),
                         dict(BLOBS), {**BLOBS, "core/x/src/b.cpp": "b1"})
        self.assertEqual(out["targets"]["pulp-x"]["verdict"], "unknown")
        self.assertFalse(cic.object_source("<build>/core/x/CMakeFiles/pulp-x.dir/src/b.cpp.o",
                                           lambda p: p in BLOBS and p in {"core/x/src/b.cpp"})[0])

    def test_an_untracked_source_is_unknown_even_when_every_tracked_input_is_equal(self):
        objects = {**OBJECTS, "<build>/test/CMakeFiles/pulp-test-x.dir/generated_marker.cpp.o": []}
        out = cic.census(record("b" * 40, objects), record("h" * 40, objects), BLOBS, dict(BLOBS))
        self.assertEqual(out["targets"]["pulp-test-x"]["verdict"], "unknown")
        self.assertEqual(out["unknown_by_reason"],
                         {"source not tracked (generated or outside the checkout)": 1})

    def test_output_states_its_label_coverage_and_blind_spot(self):
        out = self.run_census(dict(BLOBS), stale=(OBJ_A,))
        self.assertEqual(out["label"], "same compile inputs (recorded object deps)")
        self.assertTrue(out["shadow"])
        self.assertEqual(out["coverage"], "1/2 targets with recorded deps")
        self.assertEqual(out["header_blind_spot"]["unknown_targets"], 1)
        self.assertNotIn("pulp-tool", out["targets"])  # compiles nothing


class EndToEndTest(unittest.TestCase):
    def git(self, repo: Path, *args: str) -> str:
        return subprocess.run(["git", "-C", str(repo), *args], check=True, capture_output=True,
                              text=True, encoding="utf-8").stdout.strip()

    def test_a_committed_source_edit_shows_as_changed_through_git(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            repo = root / "repo"
            (repo / "core/x/src").mkdir(parents=True)
            (repo / "core/x/include").mkdir(parents=True)
            (repo / "test").mkdir()
            self.git(root, "init", "-q", str(repo))
            for rel, text in (("core/x/src/a.cpp", "int a;"), ("core/x/include/x.hpp", "#pragma once"),
                              ("test/test_x.cpp", "int t;")):
                (repo / rel).write_text(text, encoding="utf-8")
            self.git(repo, "add", "-A")
            self.git(repo, "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-qm", "base")
            base = self.git(repo, "rev-parse", "HEAD")
            (repo / "test/test_x.cpp").write_text("int t = 1;", encoding="utf-8")
            self.git(repo, "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-qam", "edit")
            head = self.git(repo, "rev-parse", "HEAD")
            for name, sha in (("base", base), ("head", head)):
                d = root / name
                d.mkdir()
                r = record(sha, OBJECTS)
                (d / "job.json").write_text(json.dumps({"merge_sha": sha}), encoding="utf-8")
                (d / f"codemodel-{sha}.json").write_text(json.dumps(r["codemodel"]), encoding="utf-8")
                (d / f"object-deps-{sha}.json").write_text(json.dumps(r["deps"]), encoding="utf-8")
            out = root / "census.json"
            rc = cic.main(["--repo", str(repo), "--base-record", str(root / "base"),
                           "--head-record", str(root / "head"), "--out", str(out)])
            self.assertEqual(rc, 0)
            doc = json.loads(out.read_text(encoding="utf-8"))
            self.assertEqual(doc["targets"]["pulp-test-x"]["verdict"], "changed")
            self.assertEqual(doc["targets"]["pulp-x"]["verdict"], "same")
            self.assertEqual(cic.main(["--repo", str(repo), "--base-record", str(root / "nope"),
                                       "--head-record", str(root / "head")]), 2)


if __name__ == "__main__":
    unittest.main()
