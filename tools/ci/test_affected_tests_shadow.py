#!/usr/bin/env python3
"""Tests for tools/ci/affected_tests_shadow.py (shadow-mode affected-test set).

A small synthetic Ninja graph stands in for the real one:

    core/a.cpp ─┐                  test/t_a.cpp ──► t_a.o ─┐
                ├► a.o ─► liba.a ─────────────────────────┴► test/pulp-test-a
    core/a.hpp ─┘                  test/t_b.cpp ──► t_b.o ──► test/pulp-test-b
    (header dep recorded by ninja -t deps, not by build.ninja)

plus a tool `tools/tool` (from core/tool.cpp) that pulp-test-b spawns at run
time: the codemodel records it as one of pulp-test-b's `dependencies`
(add_dependencies), and nothing in build.ninja connects the two, and a
script-driven test (`python3 tools/scripts/check.py`). What must hold:
- a source change reaches the executables that link it, through the
  recorded header deps, and only those;
- order-only (`||`) inputs never propagate;
- a change to a spawned tool reaches the tests that spawn it through the
  codemodel edge and not through the graph, and with no codemodel every test
  is selected;
- a CMake change, an empty diff, or a changed file no edge reads (and that is
  not a known non-input) selects every test;
- script-driven tests are selected whenever a script surface changed, and not
  otherwise;
- a failure outside the selection is counted by name; a failure inside it is
  not; an unreadable input yields exit 2 and no annotation.

Run:
    python3 tools/ci/test_affected_tests_shadow.py
"""
from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import affected_tests_shadow as ats  # noqa: E402
from spawn_closure import SpawnIndex  # noqa: E402

NO_SPAWNS = SpawnIndex({})
SPAWNS = SpawnIndex({
    "pulp-test-b": {"type": "EXECUTABLE", "artifacts": ["<build>/test/pulp-test-b"], "dependencies": ["tool"]},
    "tool": {"type": "EXECUTABLE", "artifacts": ["<build>/tools/tool"], "dependencies": []},
})


class Fixture:
    def __init__(self, tmp: Path) -> None:
        self.src = tmp / "src"
        self.build = tmp / "src" / "build"
        for rel in ("core/a.cpp", "core/a.hpp", "core/tool.cpp", "test/t_a.cpp", "test/t_b.cpp",
                    "tools/scripts/check.py", "docs/x.md", "CMakeLists.txt", "misc/data.bin"):
            p = self.src / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text("x\n", encoding="utf-8")
        for rel in ("test/pulp-test-a", "test/pulp-test-b", "tools/tool"):
            p = self.build / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text("", encoding="utf-8")
        s = str(self.src)
        self.ninja = textwrap.dedent(f"""\
            rule CXX_COMPILER
              command = cc
            rule CXX_STATIC_LIBRARY_LINKER
              command = ar
            rule CXX_EXECUTABLE_LINKER
              command = ld
            build cmake_object_order_depends_target_a: phony
            build core/a.o: CXX_COMPILER {s}/core/a.cpp || cmake_object_order_depends_target_a
            build core/liba.a: CXX_STATIC_LIBRARY_LINKER core/a.o
            build test/t_a.o: CXX_COMPILER {s}/test/t_a.cpp || cmake_object_order_depends_target_a
            build test/t_b.o: CXX_COMPILER {s}/test/t_b.cpp || core/liba.a
            build test/pulp-test-a | test/pulp-test-a.stamp: CXX_EXECUTABLE_LINKER test/t_a.o core/liba.a
            build test/pulp-test-b | test/pulp-test-b.stamp: CXX_EXECUTABLE_LINKER test/t_b.o || tools/tool
            build core/tool.o: CXX_COMPILER {s}/core/tool.cpp
            build tools/tool: CXX_EXECUTABLE_LINKER core/tool.o
            """)
        self.deps = textwrap.dedent(f"""\
            core/a.o: #deps 2, deps mtime 1 (VALID)
                {s}/core/a.cpp
                {s}/core/a.hpp

            test/t_a.o: #deps 1, deps mtime 1 (VALID)
                {s}/test/t_a.cpp

            test/t_b.o: #deps 1, deps mtime 1 (VALID)
                {s}/test/t_b.cpp

            core/tool.o: #deps 1, deps mtime 1 (VALID)
                {s}/core/tool.cpp
            """)
        b = str(self.build)
        self.inventory = {"tests": [
            {"name": "A: one", "command": [f"{b}/test/pulp-test-a", "A: one"], "properties": []},
            {"name": "A: two", "command": [f"{b}/test/pulp-test-a", "A: two"], "properties": []},
            {"name": "B: one", "command": [f"{b}/test/pulp-test-b", "B: one"], "properties": []},
            {"name": "check-script", "command": ["/usr/bin/python3", f"{s}/tools/scripts/check.py"],
             "properties": [{"name": "WORKING_DIRECTORY", "value": s}]},
            {"name": "declared-script", "command": ["/usr/bin/python3", f"{s}/tools/scripts/declared.py"],
             "properties": []},
        ]}
        self.script_inputs = {"declared-script": ["tools/scripts/declared.py", "tools/scripts/lib/"]}

    def compute(self, changed: list[str], failed: list[str] = (), script_inputs=None,
                spawns: SpawnIndex | None = NO_SPAWNS) -> dict:
        return ats.compute(self.build, self.src, ats.parse_build_ninja(self.ninja),
                           ats.parse_ninja_deps(self.deps), self.inventory, changed, list(failed),
                           self.script_inputs if script_inputs is None else script_inputs, None, spawns)


class AffectedSetTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.fx = Fixture(Path(tmp.name))

    def selected(self, changed, failed=()):
        r = self.fx.compute(changed, failed)
        return r, r["selected"]

    def test_source_change_reaches_linked_executables_only(self) -> None:
        r, n = self.selected(["core/a.cpp"])
        self.assertEqual(n, 2, r)  # both A cases; B links no a.o; script untouched
        self.assertFalse(r["select_all"])
        self.assertEqual(r["reason"], "graph")

    def test_header_dependency_comes_from_ninja_deps(self) -> None:
        r, n = self.selected(["core/a.hpp"])
        self.assertEqual(n, 2, r)

    def test_order_only_inputs_do_not_propagate(self) -> None:
        # t_b.o lists core/liba.a only as an order-only input.
        r, n = self.selected(["core/a.cpp"])
        self.assertEqual(n, 2, r)
        r, n = self.selected(["test/t_b.cpp"])
        self.assertEqual(n, 1, r)

    def test_a_spawned_tool_change_reaches_the_tests_that_spawn_it(self) -> None:
        # The graph alone: test/pulp-test-b reaches tools/tool only through
        # `||`, so a tool change selects nothing. That is the stale-pass gap.
        r = self.fx.compute(["core/tool.cpp"])
        self.assertEqual((r["selected"], r["compiled_selected_by_spawn"]), (0, 0), r)
        # With the codemodel edge, both B cases and only those.
        r = self.fx.compute(["core/tool.cpp"], spawns=SPAWNS)
        self.assertEqual((r["selected"], r["compiled_selected_by_spawn"], r["reason"]), (1, 1, "graph"), r)
        self.assertEqual(self.fx.compute(["core/a.cpp"], spawns=SPAWNS)["compiled_selected_by_spawn"], 0)

    def test_no_codemodel_selects_everything(self) -> None:
        r = self.fx.compute(["core/tool.cpp"], spawns=None)
        self.assertEqual((r["selected"], r["select_all"], r["reason"]),
                         (5, True, "no codemodel: spawn edges unknown"), r)

    def test_cmake_change_selects_everything(self) -> None:
        r, n = self.selected(["CMakeLists.txt"])
        self.assertEqual((n, r["select_all"], r["reason"]), (5, True, "cmake changed"))

    def test_empty_diff_selects_everything(self) -> None:
        r, n = self.selected([])
        self.assertEqual((n, r["reason"]), (5, "empty diff"))

    def test_unread_changed_file_fails_closed(self) -> None:
        r, n = self.selected(["misc/data.bin"])
        self.assertEqual(n, 5, r)
        self.assertEqual(r["unread_changed"], ["misc/data.bin"])

    def test_known_non_inputs_select_nothing(self) -> None:
        r, n = self.selected(["docs/x.md"])
        self.assertEqual(n, 0, r)

    def test_script_surface_selects_only_undeclared_script_tests(self) -> None:
        # check-script has no declared inputs: any script-surface change selects it.
        # declared-script lists its inputs: an unrelated tools/ change leaves it out.
        r, n = self.selected(["tools/scripts/other.py"])
        self.assertEqual(n, 1, r)
        self.assertEqual(r["scripts_changed"], True)
        self.assertEqual((r["script_declared"], r["script_undeclared"]), (1, 1))
        self.assertEqual((r["script_selected_declared"], r["script_selected_undeclared"]), (0, 1))

    def test_declared_script_test_is_selected_by_its_inputs(self) -> None:
        # The entry script is on the command line, so the graph hop already
        # selects it; the declared list is what reaches the inputs behind it.
        # (the undeclared check-script is selected too: any script-surface
        # change is a fail-closed hit for a test without a list.)
        r, n = self.selected(["tools/scripts/declared.py"])
        self.assertEqual(n, 2, r)
        self.assertEqual(r["script_selected_undeclared"], 1, r)
        r, n = self.selected(["tools/scripts/lib/util.py"])   # directory input
        self.assertEqual(r["script_selected_declared"], 1, r)
        r, n = self.selected([ats.SCRIPT_INPUTS_LIST])        # the list itself moved
        self.assertEqual(r["script_selected_declared"], 1, r)

    def test_ledger_data_and_cmake_changes_select_the_windows_ledger_audit(self) -> None:
        # The audit reads the ledger TSV and both in-tree CMake files directly,
        # so each must reach it through the committed declared inputs.
        inputs = ats.load_script_inputs(Path(__file__).resolve().parents[2])
        declared = inputs["vellum-mode-ledger-windows-audit"]
        for path in ("integrations/pulp-vellum/cmake/vellum-mode-ledger-windows.tsv",
                     "integrations/pulp-vellum/cmake/PulpVellumUiInTree.cmake",
                     "integrations/pulp-vellum/cmake/PulpVellumUiInTreeTests.cmake"):
            self.assertTrue(ats.declared_hit(declared, [path]), path)
        # Control: a file the audit does not read stays unselected.
        self.assertFalse(ats.declared_hit(declared, ["integrations/pulp-vellum/unrelated.txt"]))

    def test_without_a_list_every_script_test_keeps_the_fail_closed_rule(self) -> None:
        r = self.fx.compute(["tools/scripts/other.py"], script_inputs={})
        self.assertEqual(r["selected"], 2, r)
        self.assertEqual(r["script_undeclared"], 2)

    def compiled(self, changed, data):
        return ats.compute(self.fx.build, self.fx.src, ats.parse_build_ninja(self.fx.ninja),
                           ats.parse_ninja_deps(self.fx.deps), self.fx.inventory, changed, [],
                           self.fx.script_inputs, data, NO_SPAWNS)

    def test_declared_compiled_data_selects_its_executable_by_its_inputs(self) -> None:
        data = {"pulp-test-a": {"kind": "compiled", "data": "declared",
                                "inputs": ["test/fixtures/a", "tools/templates/*/ui/main.js"]}}
        # Both A cases, plus the undeclared check-script (a test/ data file is
        # script surface for a test with no list entry).
        r = self.compiled(["test/fixtures/a/clip.wav"], data)
        self.assertEqual((r["selected"], r["compiled_selected_by_data"]), (3, 2), r)
        r = self.compiled(["tools/templates/gain/ui/main.js"], data)       # a declared glob
        self.assertEqual(r["compiled_selected_by_data"], 2, r)
        r = self.compiled(["test/fixtures/b/other.wav"], data)             # a fixture it does not read
        self.assertEqual(r["compiled_selected_by_data"], 0, r)
        r = self.compiled([ats.SCRIPT_INPUTS_LIST], data)                  # the list itself moved
        self.assertEqual(r["compiled_selected_by_data"], 2, r)

    def test_creating_an_absent_path_reselects_its_prober(self) -> None:
        # (A root file no edge reads already selects everything; one under
        # test/ is left to the declared inputs, which is what this proves.)
        data = {"pulp-test-a": {"kind": "compiled", "data": "declared",
                                "inputs": ["test/fixtures/a", "!test/fixtures/probe.lock"]}}
        r = self.compiled(["test/fixtures/probe.lock"], data)               # the probed file appears
        self.assertEqual(r["compiled_selected_by_data"], 2, r)
        r = self.compiled(["test/fixtures/other.lock"], data)               # a different path
        self.assertEqual(r["compiled_selected_by_data"], 0, r)

    def test_undeclared_compiled_data_is_never_skipped(self) -> None:
        data = {"pulp-test-b": {"kind": "compiled", "data": "undeclared", "inputs": []}}
        r = self.compiled(["docs/guide.md"], data)                         # nothing any graph reads
        self.assertEqual(r["selected"], 1, r)
        self.assertEqual(r["compiled_data_undeclared"], 1, r)
        self.assertEqual(self.compiled(["docs/guide.md"], {})["selected"], 0)

    def test_a_whole_checkout_reader_is_never_skipped(self) -> None:
        whole = {"pulp-test-b": {"kind": "compiled", "data": "whole_checkout", "inputs": []}}
        r = self.compiled(["docs/guide.md"], whole)                         # nothing any graph reads
        self.assertEqual((r["selected"], r["compiled_whole_checkout"], r["compiled_data_undeclared"]), (1, 1, 0), r)
        self.assertEqual(self.compiled(["docs/guide.md"], {})["selected"], 0)

    def test_a_data_state_this_reader_does_not_know_is_never_skipped(self) -> None:
        # A newer list may carry a state this selector predates; it must fail closed.
        future = {"pulp-test-b": {"kind": "compiled", "data": "some_future_state", "inputs": []}}
        r = self.compiled(["docs/guide.md"], future)
        self.assertEqual((r["selected"], r["compiled_data_undeclared"]), (1, 1), r)

    def test_a_directory_on_the_command_line_is_read_through(self) -> None:
        corpus = self.fx.src / "test" / "fixtures" / "corpus"
        corpus.mkdir(parents=True)
        (corpus / "case.json").write_text("{}\n", encoding="utf-8")
        self.fx.inventory["tests"].append(
            {"name": "corpus-run", "command": [f"{self.fx.build}/test/pulp-test-b", "--corpus", str(corpus)],
             "properties": []})
        # Reported as failed, it lands outside the selection exactly when skipped.
        skipped = lambda changed: "corpus-run" in self.fx.compute(changed, ["corpus-run"])["failed_outside_names"]
        self.assertFalse(skipped(["test/fixtures/corpus/case.json"]))   # a file inside it
        self.assertTrue(skipped(["test/fixtures/corpusx/case.json"]))   # a sibling prefix

    def test_an_undeclared_spawner_is_never_skipped(self) -> None:
        undeclared = {"pulp-test-b": {"kind": "compiled", "data": "none", "inputs": [], "spawns": "undeclared"}}
        r = self.compiled(["docs/guide.md"], undeclared)                    # nothing any graph reads
        self.assertEqual((r["selected"], r["compiled_spawns_undeclared"]), (1, 1), r)
        for state in ("declared", "none"):                                  # an edge, or a reviewed NONE
            r = self.compiled(["docs/guide.md"], {"pulp-test-b": dict(undeclared["pulp-test-b"], spawns=state)})
            self.assertEqual((r["selected"], r["compiled_spawns_undeclared"]), (0, 0), (state, r))

    def test_failures_outside_the_selection_are_counted_by_name(self) -> None:
        r, _ = self.selected(["core/a.cpp"], failed=["A: one", "B: one", "check-script"])
        self.assertEqual(r["failed_outside_selection"], 2)
        self.assertEqual(r["failed_outside_names"], ["B: one", "check-script"])
        r, _ = self.selected(["core/a.cpp"], failed=["A: two"])
        self.assertEqual(r["failed_outside_selection"], 0)


class ParsersAndCliTests(unittest.TestCase):
    def test_build_ninja_parser_reads_outputs_inputs_and_drops_order_only(self) -> None:
        edges = ats.parse_build_ninja("build a.o | a.d: CXX x.cpp | pch.h || phony_dep\n")
        self.assertEqual(edges, [(["a.o"], ["x.cpp", "pch.h"], "CXX")])

    def test_junit_failures(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp, "j.xml")
            p.write_text('<testsuite><testcase name="ok"/><testcase name="bad"><failure/></testcase>'
                         '<testcase name="err"><error/></testcase></testsuite>', encoding="utf-8")
            self.assertEqual(ats.junit_failures(p), ["bad", "err"])

    def test_cli_exits_2_without_an_annotation_when_an_input_is_missing(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            proc = subprocess.run([sys.executable, str(HERE / "affected_tests_shadow.py"),
                                   "--build-dir", tmp, "--source-root", tmp, "--base", "HEAD~1",
                                   "--selected-json", f"{tmp}/none.json", "--junit", f"{tmp}/none.xml"],
                                  capture_output=True, text=True, timeout=60)
        self.assertEqual(proc.returncode, 2, proc.stderr)
        self.assertNotIn("::notice", proc.stdout)
        self.assertIn("no verdict", proc.stderr)

    def run_cli(self, touched: str, codemodel: bool = True) -> dict:
        with tempfile.TemporaryDirectory() as tmp:
            fx = Fixture(Path(tmp))
            (fx.build / "build.ninja").write_text(fx.ninja, encoding="utf-8")
            (fx.build / "deps.txt").write_text(fx.deps, encoding="utf-8")
            (fx.build / "selected.json").write_text(json.dumps(fx.inventory), encoding="utf-8")
            (fx.build / "ctest.junit.xml").write_text(
                '<testsuite><testcase name="B: one"><failure/></testcase></testsuite>', encoding="utf-8")
            if codemodel:
                write_reply(fx.build, fx.src)
            env = {"PATH": "/usr/bin:/bin:/opt/homebrew/bin", "GIT_AUTHOR_NAME": "t",
                   "GIT_AUTHOR_EMAIL": "t@t", "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@t"}
            git = lambda *a: subprocess.run(["git", "-C", str(fx.src), *a], check=True, env=env,
                                            capture_output=True, text=True)
            git("init", "-q"); git("add", "-A"); git("commit", "-q", "-m", "base")
            (fx.src / touched).write_text("y\n", encoding="utf-8")
            git("commit", "-q", "-am", f"touch {touched}")
            proc = subprocess.run([sys.executable, str(HERE / "affected_tests_shadow.py"),
                                   "--build-dir", str(fx.build), "--source-root", str(fx.src),
                                   "--base", "HEAD~1", "--head", "HEAD",
                                   "--selected-json", str(fx.build / "selected.json"),
                                   "--junit", str(fx.build / "ctest.junit.xml"),
                                   "--deps-file", str(fx.build / "deps.txt"), "--event", "merge_group"],
                                  capture_output=True, text=True, timeout=60)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        line = [ln for ln in proc.stdout.splitlines() if ln.startswith("::notice title=affected-tests-shadow::")]
        self.assertEqual(len(line), 1, proc.stdout)
        return json.loads(line[0].split("::", 2)[2])

    def test_cli_annotates_a_computed_verdict(self) -> None:
        rec = self.run_cli("core/a.cpp")
        self.assertEqual((rec["schema"], rec["selected"], rec["total"]), (ats.SCHEMA, 2, 5))
        self.assertEqual(rec["failed_outside_selection"], 1)
        self.assertEqual(rec["event"], "merge_group")

    def test_cli_reads_spawn_edges_from_the_codemodel(self) -> None:
        rec = self.run_cli("core/tool.cpp")
        self.assertEqual((rec["selected"], rec["compiled_selected_by_spawn"], rec["reason"]), (1, 1, "graph"), rec)
        self.assertEqual(rec["failed_outside_selection"], 0)

    def test_cli_without_a_codemodel_selects_everything(self) -> None:
        rec = self.run_cli("core/a.cpp", codemodel=False)
        self.assertEqual((rec["selected"], rec["reason"]), (5, "no codemodel: spawn edges unknown"), rec)


def write_reply(build: Path, src: Path) -> None:
    """A CMake file-API reply in which pulp-test-b depends on the tool it spawns."""
    reply = build / ".cmake" / "api" / "v1" / "reply"
    reply.mkdir(parents=True)
    targets = {
        "pulp-test-a": {"type": "EXECUTABLE", "artifacts": [{"path": "test/pulp-test-a"}]},
        "pulp-test-b": {"type": "EXECUTABLE", "artifacts": [{"path": "test/pulp-test-b"}],
                        "dependencies": [{"id": "tool::@1"}]},
        "tool": {"type": "EXECUTABLE", "artifacts": [{"path": "tools/tool"}]},
    }
    refs = []
    for name, record in targets.items():
        (reply / f"target-{name}.json").write_text(json.dumps({"name": name, **record}), encoding="utf-8")
        refs.append({"id": f"{name}::@1", "jsonFile": f"target-{name}.json"})
    (reply / "codemodel-v2.json").write_text(json.dumps({
        "configurations": [{"targets": refs}], "paths": {"build": str(build), "source": str(src)}}), encoding="utf-8")
    (reply / "index-1.json").write_text(json.dumps(
        {"reply": {"codemodel-v2": {"jsonFile": "codemodel-v2.json"}}}), encoding="utf-8")


class RealpathMemoTests(unittest.TestCase):
    """The graph resolves every spelling Ninja recorded through the shared
    memo (`codemodel_digest.realpath`), once per distinct spelling. On the
    gate that is ~4 million calls over ~20 thousand paths; resolving each
    call afresh made this instrument minutes long. The result must not move.

    The once-per-spelling assertion counts every os.path.realpath call made
    during compute(), including any from Path.resolve(). That is deliberate:
    a new uncached resolution in the graph's hot path is exactly the
    regression this guards, so route it through the memo instead."""

    def setUp(self) -> None:
        import codemodel_digest
        self.cd = codemodel_digest
        codemodel_digest.realpath_cache_clear()
        self.addCleanup(codemodel_digest.realpath_cache_clear)
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.fx = Fixture(Path(tmp.name))

    def test_each_spelling_is_resolved_once_and_the_answer_is_unchanged(self) -> None:
        calls: list[str] = []
        real = os.path.realpath

        def counting(path, *args, **kwargs):
            calls.append(os.fspath(path))
            return real(path, *args, **kwargs)

        with mock.patch.object(os.path, "realpath", counting):
            first = self.fx.compute(["core/a.cpp"])
            second = self.fx.compute(["core/a.cpp"])
        self.assertEqual(first, second)
        self.assertEqual(first["selected"], 2, first)
        self.assertTrue(calls)
        self.assertEqual(len(calls), len(set(calls)), sorted(calls))
        # The same verdict as resolving every spelling uncached.
        self.cd.realpath_cache_clear()
        with mock.patch.object(self.cd, "realpath", os.path.realpath):
            uncached = self.fx.compute(["core/a.cpp"])
        self.assertEqual(first, uncached)


if __name__ == "__main__":
    unittest.main()
