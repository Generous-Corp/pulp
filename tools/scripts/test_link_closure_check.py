#!/usr/bin/env python3
"""Tests for link_closure_check.py.

Each case builds a small link graph and asserts what the walk reports. The
negative controls matter most: a walk that only read direct edges, or ignored
$<LINK_ONLY:> entries, would pass every real graph and prove nothing, so the
cases below put the forbidden target behind an intermediate archive and behind a
PRIVATE static link and require it to be found.
"""

from __future__ import annotations

import io
import json
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import link_closure_check as lcc  # noqa: E402


def graph_text(records: dict[str, tuple[str, ...]], padding: int = 25) -> str:
    """records: name -> (LINK_LIBRARIES, INTERFACE_LINK_LIBRARIES[, SOURCES])."""
    lines = [f"{name}\tSTATIC_LIBRARY\t" + "\t".join(fields) for name, fields in records.items()]
    lines += [f"pulp-pad-{index}\tSTATIC_LIBRARY\t\t" for index in range(padding)]
    return "\n".join(lines) + "\n"


class ClosureWalk(unittest.TestCase):
    def run_check(self, records: dict[str, tuple[str, str]], roots: list[str],
                  forbid: list[str], allow: list[str] | None = None,
                  padding: int = 25) -> tuple[int, str, str]:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "graph.tsv"
            path.write_text(graph_text(records, padding), encoding="utf-8")
            argv = ["--graph", str(path)]
            for root in roots:
                argv += ["--root", root]
            for pattern in forbid:
                argv += ["--forbid", pattern]
            for edge in allow or []:
                argv += ["--allow", edge]
            out, err = io.StringIO(), io.StringIO()
            with redirect_stdout(out), redirect_stderr(err):
                code = lcc.main(argv)
            return code, out.getvalue(), err.getvalue()

    def test_clean_closure_passes(self) -> None:
        records = {"pulp-a": ("pulp::b", "pulp::b"), "pulp-b": ("pulp::runtime", ""),
                   "pulp-runtime": ("", "")}
        code, out, _ = self.run_check(records, ["pulp-a"], ["pulp-view*"])
        self.assertEqual(code, 0)
        self.assertIn("PASS pulp-a", out)

    def test_direct_forbidden_link_is_reported(self) -> None:
        records = {"pulp-a": ("pulp::view-core", "pulp::view-core"), "pulp-view-core": ("", "")}
        code, _, err = self.run_check(records, ["pulp-a"], ["pulp-view*"])
        self.assertEqual(code, 1)
        self.assertIn("FAIL pulp-a reaches pulp-view-core: pulp-a -> pulp-view-core", err)

    def test_forbidden_target_behind_an_intermediate_archive_is_reported(self) -> None:
        records = {"pulp-a": ("pulp::mid", "pulp::mid"), "pulp-mid": ("pulp::canvas", ""),
                   "pulp-canvas": ("", "")}
        code, _, err = self.run_check(records, ["pulp-a"], ["pulp-canvas"])
        self.assertEqual(code, 1)
        self.assertIn("pulp-a -> pulp-mid -> pulp-canvas", err)

    def test_private_static_link_only_edge_is_followed(self) -> None:
        # A PRIVATE link of a static library shows in LINK_LIBRARIES and as a
        # $<LINK_ONLY:...> entry in INTERFACE_LINK_LIBRARIES. Either alone must do.
        records = {"pulp-a": ("", "pulp::mid"), "pulp-mid": ("", "$<LINK_ONLY:pulp::canvas>"),
                   "pulp-canvas": ("", "")}
        code, _, err = self.run_check(records, ["pulp-a"], ["pulp-canvas"])
        self.assertEqual(code, 1)
        self.assertIn("pulp-mid -> pulp-canvas", err)

    def test_spellings_are_one_target(self) -> None:
        records = {"pulp-a": ("Pulp::view", ""), "pulp-view": ("", "")}
        code, _, err = self.run_check(records, ["Pulp::a"], ["pulp-view"])
        self.assertEqual(code, 1)
        self.assertIn("pulp-a reaches pulp-view", err)

    def test_generator_expression_wrappers_are_stripped(self) -> None:
        records = {"pulp-a": ("$<$<CONFIG:Debug>:pulp::view>;$<BUILD_INTERFACE:pulp::runtime>", ""),
                   "pulp-view": ("", ""), "pulp-runtime": ("", "")}
        code, _, err = self.run_check(records, ["pulp-a"], ["pulp-view"])
        self.assertEqual(code, 1)
        self.assertIn("pulp-a -> pulp-view", err)

    def test_a_longer_name_is_not_the_forbidden_one(self) -> None:
        records = {"pulp-a": ("pulp::renderer-docs", ""), "pulp-renderer-docs": ("", "")}
        code, _, _ = self.run_check(records, ["pulp-a"], ["pulp-render"])
        self.assertEqual(code, 0)

    def test_glob_patterns_match_families(self) -> None:
        records = {"pulp-a": ("pulp::view-audio", ""), "pulp-view-audio": ("", "")}
        self.assertEqual(self.run_check(records, ["pulp-a"], ["pulp-view*"])[0], 1)
        self.assertEqual(self.run_check(records, ["pulp-a"], ["pulp-canvas*"])[0], 0)

    def test_allowed_edge_is_exempt_and_named(self) -> None:
        records = {"pulp-a": ("pulp::format", ""), "pulp-format": ("pulp::view-core", ""),
                   "pulp-view-core": ("", "")}
        code, out, _ = self.run_check(records, ["pulp-a"], ["pulp-view*"],
                                      allow=["pulp-format>pulp-view-core"])
        self.assertEqual(code, 0)
        self.assertIn("allowed edge pulp-format -> pulp-view-core", out)

    def test_cycles_terminate(self) -> None:
        records = {"pulp-a": ("pulp::b", ""), "pulp-b": ("pulp::a", "")}
        self.assertEqual(self.run_check(records, ["pulp-a"], ["pulp-view*"])[0], 0)

    # The routes below each reached pulp-canvas past an earlier version of the
    # check and its graph writer.

    def test_target_not_named_pulp_is_walked(self) -> None:
        records = {"pulp-a": ("gpu_helper", ""), "gpu_helper": ("pulp::canvas", ""),
                   "pulp-canvas": ("", "")}
        code, _, err = self.run_check(records, ["pulp-a"], ["pulp-canvas"])
        self.assertEqual(code, 1)
        self.assertIn("pulp-a -> gpu_helper -> pulp-canvas", err)

    def test_raw_archive_path_names_its_target(self) -> None:
        for path in ("/x/build/core/canvas/libpulp-canvas.a", "C:/b/pulp-canvas.lib",
                     "/x/libpulp-canvas.dylib", "/x/libpulp-canvas.so.1"):
            with self.subTest(path=path):
                records = {"pulp-a": (path, ""), "pulp-canvas": ("", "")}
                code, _, err = self.run_check(records, ["pulp-a"], ["pulp-canvas"])
                self.assertEqual(code, 1)
                self.assertIn("pulp-a -> pulp-canvas", err)

    def test_target_objects_source_is_an_edge(self) -> None:
        records = {"pulp-a": ("", "", "$<TARGET_OBJECTS:objs>;x.cpp"),
                   "objs": ("pulp::canvas", ""), "pulp-canvas": ("", "")}
        code, _, err = self.run_check(records, ["pulp-a"], ["pulp-canvas"])
        self.assertEqual(code, 1)
        self.assertIn("pulp-a -> objs -> pulp-canvas", err)

    def test_forbid_patterns_are_spelled_like_roots(self) -> None:
        records = {"pulp-a": ("pulp::canvas", ""), "pulp-canvas": ("", "")}
        for pattern in ("pulp::canvas", "Pulp::Canvas", "pulp::canv*"):
            with self.subTest(pattern=pattern):
                self.assertEqual(self.run_check(records, ["pulp-a"], [pattern])[0], 1)

    def test_imported_target_is_walked(self) -> None:
        records = {"pulp-a": ("", "VellumGpuRuntime::Device"),
                   "VellumGpuRuntime::Device": ("", "pulp::canvas;skia::skia"),
                   "skia::skia": ("", ""), "pulp-canvas": ("", "")}
        code, _, err = self.run_check(records, ["pulp-a"], ["pulp-canvas"])
        self.assertEqual(code, 1)
        self.assertIn("pulp-a -> vellumgpuruntime::device -> pulp-canvas", err)

    def test_missing_root_is_inconclusive_not_a_pass(self) -> None:
        code, _, err = self.run_check({"pulp-a": ("", "")}, ["pulp-gone"], ["pulp-view*"])
        self.assertEqual(code, 2)
        self.assertIn("INCONCLUSIVE", err)

    def test_missing_intermediate_record_is_inconclusive_not_a_pass(self) -> None:
        for mid in ("pulp-mid", "Bridge::telemetry"):
            with self.subTest(mid=mid):
                records = {"pulp-a": (mid, mid)}
                code, _, err = self.run_check(records, ["pulp-a"], ["pulp-view*"])
                self.assertEqual(code, 2)
                self.assertIn("INCONCLUSIVE", err)
                self.assertIn("no record", err)

    def test_recorded_external_leaves_and_plain_words_are_clean(self) -> None:
        records = {"pulp-a": ("pthread;m;-Wl,-x", "Threads::Threads"),
                   "Threads::Threads": ("", "")}
        code, _, _ = self.run_check(records, ["pulp-a"], ["pulp-view*"])
        self.assertEqual(code, 0)

    def test_malformed_record_is_inconclusive(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "graph.tsv"
            path.write_text(graph_text({"pulp-a": ("pulp-mid", "")}) + "pulp-mid\tSTATIC_LIBRARY\n",
                            encoding="utf-8")
            out, err = io.StringIO(), io.StringIO()
            with redirect_stdout(out), redirect_stderr(err):
                code = lcc.main(["--graph", str(path), "--root", "pulp-a",
                                 "--forbid", "pulp-view*"])
            self.assertEqual(code, 2)
            self.assertIn("malformed", err.getvalue())

    def test_missing_record_of_a_recorded_target_reference_is_inconclusive(self) -> None:
        # `gpu_helper` is an ordinary name; only the writer's refs field says it is a target.
        records = {"pulp-a": ("gpu_helper", "", "", "gpu_helper")}
        code, _, err = self.run_check(records, ["pulp-a"], ["pulp-view*"])
        self.assertEqual(code, 2)
        self.assertIn("no record", err)

    def test_clean_archive_path_passes(self) -> None:
        records = {"pulp-a": ("C:/build/pulp-runtime.lib", ""), "pulp-runtime": ("", "")}
        code, _, err = self.run_check(records, ["pulp-a"], ["pulp-view*"])
        self.assertEqual((code, err), (0, ""))

    def test_cross_directory_scope_markers_are_not_targets(self) -> None:
        link = "pulp::b;::@(0x5581c0);pulp::platform;::@"
        records = {"pulp-a": (link, link), "pulp-b": ("", ""), "pulp-platform": ("", "")}
        code, _, err = self.run_check(records, ["pulp-a"], ["pulp-view*"])
        self.assertEqual((code, err), (0, ""))
        records["pulp-platform"] = ("pulp::view-core", "")
        records["pulp-view-core"] = ("", "")
        self.assertEqual(self.run_check(records, ["pulp-a"], ["pulp-view*"])[0], 1)

    def test_a_tiny_graph_is_inconclusive(self) -> None:
        code, _, err = self.run_check({"pulp-a": ("", "")}, ["pulp-a"], ["pulp-view*"], padding=0)
        self.assertEqual(code, 2)
        self.assertIn("not a real build graph", err)

    def run_raw(self, text: str, roots: list[str]) -> tuple[int, str]:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "graph.tsv"
            path.write_text(text, encoding="utf-8")
            argv = ["--graph", str(path), "--forbid", "pulp-view*"]
            for root in roots:
                argv += ["--root", root]
            err = io.StringIO()
            with redirect_stdout(io.StringIO()), redirect_stderr(err):
                code = lcc.main(argv)
            return code, err.getvalue()

    def test_missing_namespaced_pulp_intermediate_record_is_inconclusive(self) -> None:
        records = {"pulp-root": ("pulp::mid", "pulp::mid")}
        code, _, err = self.run_check(records, ["pulp-root"], ["pulp-view*"])
        self.assertEqual(code, 2)
        self.assertIn("pulp-mid", err)
        self.assertIn("no record", err)

    def test_missing_namespaced_target_record_is_inconclusive_when_writer_lists_it(self) -> None:
        text = graph_text({"pulp-root": ("vendor::lib", "", "", "vendor::lib")})
        code, _ = self.run_raw(text, ["pulp-root"])
        self.assertEqual(code, 2)

    def test_directory_scoped_imported_target_the_writer_cannot_see_is_not_held_against(self) -> None:
        records = {"pulp-root": ("Threads::Threads", "$<LINK_ONLY:Threads::Threads>", "", "Threads::Threads")}
        code, _, _ = self.run_check(records, ["pulp-root"], ["pulp-view*"])
        self.assertEqual(code, 0)

    def test_unresolved_directory_scoped_import_is_inconclusive(self) -> None:
        # The writer records a directory-scoped import in REFS even though its
        # properties cannot be read from the top-level deferred callback.
        text = graph_text({"pulp-root": ("helper_import", "", "", "helper_import")})
        code, err = self.run_raw(text, ["pulp-root"])
        self.assertEqual(code, 2)
        self.assertIn("helper_import", err)

    def test_unresolved_directory_scoped_alias_is_inconclusive(self) -> None:
        code, _, err = self.run_check({"pulp-root": ("helper_alias", "")}, ["pulp-root"],
                                      ["pulp-view*"])
        self.assertEqual(code, 2)
        self.assertIn("helper_alias", err)

    def test_missing_target_objects_record_is_inconclusive(self) -> None:
        for expr in ("$<TARGET_OBJECTS:canvas_objs>", "$<TARGET_FILE:canvas_objs>",
                     "$<TARGET_PROPERTY:canvas_objs,INTERFACE_SOURCES>"):
            code, _, err = self.run_check({"pulp-root": ("", "", expr)}, ["pulp-root"],
                                          ["pulp-view*"])
            self.assertEqual(code, 2, expr)
            self.assertIn("canvas_objs", err)

    def test_present_target_objects_record_is_walked(self) -> None:
        records = {"pulp-root": ("", "", "$<TARGET_OBJECTS:objs>"),
                   "objs": ("pulp::view-core", "")}
        code, _, err = self.run_check(records, ["pulp-root"], ["pulp-view*"])
        self.assertEqual(code, 1)
        self.assertIn("reaches pulp-view-core", err)

    def test_missing_ordinary_named_target_record_is_inconclusive(self) -> None:
        # The writer's REFS field says gpu_helper is a CMake target.
        text = graph_text({"pulp-root": ("gpu_helper", "", "", "gpu_helper")})
        code, err = self.run_raw(text, ["pulp-root"])
        self.assertEqual(code, 2)
        self.assertIn("gpu_helper", err)

    def test_opaque_directory_scoped_import_record_is_inconclusive(self) -> None:
        text = graph_text({"pulp-root": ("helper_import", ""),
                           "helper_import": ("", "")})
        text = text.replace("helper_import\tSTATIC_LIBRARY",
                            "helper_import\tIMPORTED_DIRECTORY_SCOPED", 1)
        code, err = self.run_raw(text, ["pulp-root"])
        self.assertEqual(code, 2)
        self.assertIn("helper_import", err)

    def test_ordinary_named_target_with_record_is_walked(self) -> None:
        records = {"pulp-root": ("gpu_helper", "", "", "gpu_helper"),
                   "gpu_helper": ("pulp::view-core", "")}
        code, _, err = self.run_check(records, ["pulp-root"], ["pulp-view*"])
        self.assertEqual(code, 1)
        self.assertIn("gpu_helper -> pulp-view-core", err)

    def test_truncated_record_is_inconclusive_not_a_pass(self) -> None:
        text = graph_text({"pulp-root": ("pulp::mid", "")})
        text += "pulp-mid\tSTATIC_LIBRARY\n"
        code, err = self.run_raw(text, ["pulp-root"])
        self.assertEqual(code, 2)
        self.assertIn("malformed", err)

    def test_unseen_non_leaf_imported_target_is_inconclusive(self) -> None:
        records = {"pulp-root": ("Vendor::Bridge", "$<LINK_ONLY:Vendor::Bridge>")}
        code, _, err = self.run_check(records, ["pulp-root"], ["pulp-view*"])
        self.assertEqual(code, 2)
        self.assertIn("vendor::bridge", err)
        self.assertIn("--external-ok", err)

    def test_external_ok_exempts_a_named_leaf(self) -> None:
        records = {"pulp-root": ("Vendor::Bridge", "", "", "Vendor::Bridge")}
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "graph.tsv"
            path.write_text(graph_text(records), encoding="utf-8")
            with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
                code = lcc.main(["--graph", str(path), "--root", "pulp-root", "--forbid",
                                 "pulp-view*", "--external-ok", "Vendor::Bridge"])
        self.assertEqual(code, 0)

    def test_paths_flags_and_generator_tokens_are_not_unresolved_targets(self) -> None:
        records = {"pulp-root": ("-lm;/opt/x/libfoo.a;$<BUILD_INTERFACE:/src/include>;"
                                 "$<LINK_ONLY:pthread>;src/pulp-thing.cpp", "")}
        code, _, _ = self.run_check(records, ["pulp-root"], ["pulp-view*"])
        self.assertEqual(code, 0)

    def test_named_system_library_is_not_unresolved_beside_an_opaque_import(self) -> None:
        # A directory-scoped import in the graph withdraws the "writer's refs
        # list every target" assumption, so a bare word is judged by name. bsm is
        # libbsm on macOS and must be one of the named system libraries; an
        # unnamed bare word in the same graph stays inconclusive (the control).
        def with_opaque(word: str) -> str:
            text = graph_text({"pulp-root": (word, "", "", ""), "Vendor::Bridge": ("", "")})
            return text.replace("Vendor::Bridge\tSTATIC_LIBRARY",
                                "Vendor::Bridge\tIMPORTED_DIRECTORY_SCOPED", 1)
        code, err = self.run_raw(with_opaque("bsm"), ["pulp-root"])
        self.assertEqual(code, 0, err)
        code, err = self.run_raw(with_opaque("somelib"), ["pulp-root"])
        self.assertEqual(code, 2, err)

    def test_bare_system_library_is_not_unresolved_when_writer_lists_refs(self) -> None:
        # advapi32 (Windows) is not in SYSTEM_LINK_NAMES; the writer's refs
        # field lists only real targets, so it is not a target.
        text = graph_text({"pulp-root": ("bsm;advapi32", "", "", "")})
        code, err = self.run_raw(text, ["pulp-root"])
        self.assertEqual(code, 0, err)

    def test_codemodel_path_keeps_malformed_writer_records_inconclusive(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            build = CodemodelWalk().write_model(Path(tmp) / "build", {"app": []})
            graph = lcc.Graph.from_codemodel(build, "truncated-record\n")
        self.assertTrue(graph.malformed)

    def test_scoped_leaf_named_import_with_opaque_placeholder_is_inconclusive(self) -> None:
        # skia::bridge is PR-controlled and directory scoped; the namespace does
        # not make it a leaf, so its hidden closure must not pass.
        text = graph_text({"pulp-root": ("skia::bridge", "", "", "skia::bridge"),
                           "skia::bridge": ("", "")})
        text = text.replace("skia::bridge\tSTATIC_LIBRARY",
                            "skia::bridge\tIMPORTED_DIRECTORY_SCOPED", 1)
        code, err = ClosureWalk.run_raw(self, text, ["pulp-root"])
        self.assertEqual(code, 2)
        self.assertIn("skia::bridge", err)

    def test_explicit_external_ok_still_names_an_opaque_import(self) -> None:
        text = graph_text({"pulp-root": ("skia::bridge", "", "", "skia::bridge"),
                           "skia::bridge": ("", "")})
        text = text.replace("skia::bridge\tSTATIC_LIBRARY",
                            "skia::bridge\tIMPORTED_DIRECTORY_SCOPED", 1)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "graph.tsv"
            path.write_text(text, encoding="utf-8")
            with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
                code = lcc.main(["--graph", str(path), "--root", "pulp-root", "--forbid",
                                 "pulp-view*", "--external-ok", "skia::bridge"])
        self.assertEqual(code, 0)

    def test_malformed_allow_is_inconclusive(self) -> None:
        code, _, _ = self.run_check({"pulp-a": ("", "")}, ["pulp-a"], ["pulp-view*"],
                                    allow=["nonsense"])
        self.assertEqual(code, 2)


class CodemodelWalk(unittest.TestCase):
    """The File API `dependencies` field is the only edge source for these targets."""

    def write_model(self, root: Path, targets: dict[str, list[str]]) -> Path:
        reply = root / ".cmake" / "api" / "v1" / "reply"
        reply.mkdir(parents=True)
        entries = []
        for name, deps in targets.items():
            ident = f"{name}::@abc"
            entries.append({"name": name, "id": ident, "jsonFile": f"target-{name}.json"})
            (reply / f"target-{name}.json").write_text(json.dumps({
                "name": name, "id": ident, "type": "STATIC_LIBRARY",
                "dependencies": [{"id": f"{dep}::@abc"} for dep in deps]}), encoding="utf-8")
        (reply / "codemodel-v2-x.json").write_text(json.dumps({
            "version": {"major": 2, "minor": 9},
            "configurations": [{"targets": entries}]}), encoding="utf-8")
        return root

    def test_dependencies_field_edges_are_traversed(self) -> None:
        targets = {"app": ["mid"], "mid": ["pulp-canvas"], "pulp-canvas": []}
        targets.update({f"pulp-pad-{i}": [] for i in range(25)})
        with tempfile.TemporaryDirectory() as tmp:
            build = self.write_model(Path(tmp) / "build", targets)
            graph = lcc.Graph.from_codemodel(build)
            paths = lcc.find_paths(graph, "app", ["pulp-canvas"], set())
        self.assertEqual(len(paths), 1)
        self.assertIn("mid", [graph.display(n) for n in paths[0]])

    def test_clean_dependencies_do_not_report(self) -> None:
        targets = {"app": ["mid"], "mid": [], "pulp-canvas": []}
        with tempfile.TemporaryDirectory() as tmp:
            build = self.write_model(Path(tmp) / "build", targets)
            graph = lcc.Graph.from_codemodel(build)
            self.assertEqual(lcc.find_paths(graph, "app", ["pulp-canvas"], set()), [])

    def test_flattened_dependencies_do_not_bypass_allowed_edge(self) -> None:
        # CMake flattens the static-link closure (and add_dependencies) into
        # `dependencies`, so app lists pulp-fmt-view directly. The writer's
        # record says app links only fmt, and fmt -> pulp-fmt-view is allowed.
        targets = {"app": ["fmt", "pulp-fmt-view"], "fmt": ["pulp-fmt-view"],
                   "pulp-fmt-view": []}
        tsv = ("app\tSTATIC_LIBRARY\t\tfmt\t\tfmt\n"
               "fmt\tSTATIC_LIBRARY\t\tpulp-fmt-view\t\tpulp-fmt-view\n"
               "pulp-fmt-view\tSTATIC_LIBRARY\t\t\t\t\n")
        with tempfile.TemporaryDirectory() as tmp:
            build = self.write_model(Path(tmp) / "build", targets)
            graph = lcc.Graph.from_codemodel(build, tsv)
            allowed = {("fmt", "pulp-fmt-view")}
            self.assertEqual(
                lcc.find_paths(graph, "app", ["pulp-fmt-view"], allowed), [])
            self.assertEqual(
                len(lcc.find_paths(graph, "app", ["pulp-fmt-view"], set())), 1)


    def write_model_with_sources(self, root: Path, name: str, deps: list[str]) -> Path:
        build = self.write_model(root, {n: [] for n in [name] + deps})
        reply = build / ".cmake" / "api" / "v1" / "reply"
        target = json.loads((reply / f"target-{name}.json").read_text(encoding="utf-8"))
        target["sources"] = [{"path": "src/root.cpp"}]
        (reply / f"target-{name}.json").write_text(json.dumps(target), encoding="utf-8")
        return build

    def test_native_forbidden_archive_survives_a_codemodel_source_edge(self) -> None:
        tsv = ("app\tSTATIC_LIBRARY\t/build/libpulp-canvas.a\t\t\t\n")
        with tempfile.TemporaryDirectory() as tmp:
            build = self.write_model_with_sources(Path(tmp) / "build", "app", [])
            graph = lcc.Graph.from_codemodel(build, tsv)
            self.assertEqual(len(lcc.find_paths(graph, "app", ["pulp-canvas"], set())), 1)

    def test_clean_native_record_with_a_source_edge_passes(self) -> None:
        tsv = ("app\tSTATIC_LIBRARY\t/build/libthing.a\t\t\t\n")
        with tempfile.TemporaryDirectory() as tmp:
            build = self.write_model_with_sources(Path(tmp) / "build", "app", [])
            graph = lcc.Graph.from_codemodel(build, tsv)
            self.assertEqual(len(lcc.find_paths(graph, "app", ["pulp-canvas"], set())), 0)

    def test_native_opaque_placeholder_for_a_model_only_reference_stays_opaque(self) -> None:
        tsv = ("app\tSTATIC_LIBRARY\thelper_import\t\t\thelper_import\n"
               "helper_import\tIMPORTED_DIRECTORY_SCOPED\t\t\t\t\n")
        with tempfile.TemporaryDirectory() as tmp:
            build = self.write_model_with_sources(Path(tmp) / "build", "app", [])
            graph = lcc.Graph.from_codemodel(build, tsv)
        self.assertIn("helper_import", graph.opaque)
        self.assertIn("helper_import", graph.explicit)
        unresolved: list[str] = []
        lcc.find_paths(graph, "app", ["pulp-canvas"], set(), unresolved, [])
        self.assertIn("helper_import", unresolved)

    def test_same_named_scoped_imports_resolved_by_the_model_are_not_opaque(self) -> None:
        tsv = ("app\tSTATIC_LIBRARY\thelper_import\t\t\thelper_import\n"
               "helper_import\tIMPORTED_DIRECTORY_SCOPED\t\t\t\t\n")
        with tempfile.TemporaryDirectory() as tmp:
            build = self.write_model(Path(tmp) / "build", {"app": [], "helper_import": []})
            reply = build / ".cmake" / "api" / "v1" / "reply"
            # A second sibling-directory import of the same name.
            (reply / "target-helper_import2.json").write_text(json.dumps({
                "name": "helper_import", "id": "helper_import::@def",
                "type": "INTERFACE_LIBRARY"}), encoding="utf-8")
            app = json.loads((reply / "target-app.json").read_text(encoding="utf-8"))
            app["linkLibraries"] = [{"id": "helper_import::@abc"}]
            (reply / "target-app.json").write_text(json.dumps(app), encoding="utf-8")
            model = json.loads((reply / "codemodel-v2-x.json").read_text(encoding="utf-8"))
            model["configurations"][0]["targets"].append(
                {"name": "helper_import", "id": "helper_import::@def",
                 "jsonFile": "target-helper_import2.json"})
            (reply / "codemodel-v2-x.json").write_text(json.dumps(model), encoding="utf-8")
            graph = lcc.Graph.from_codemodel(build, tsv)
        self.assertNotIn("helper_import", graph.opaque)
        unresolved: list[str] = []
        lcc.find_paths(graph, "app", ["pulp-canvas"], set(), unresolved, [])
        self.assertEqual(unresolved, [])

    def test_same_named_imports_elsewhere_do_not_hide_this_consumers_opaque_edge(self) -> None:
        # Two model targets share the name, but `app` has an edge to neither, so
        # the bare native edge and its opaque placeholder must stay.
        tsv = ("app\tSTATIC_LIBRARY\thelper_import\t\t\thelper_import\n"
               "helper_import\tIMPORTED_DIRECTORY_SCOPED\t\t\t\t\n")
        with tempfile.TemporaryDirectory() as tmp:
            build = self.write_model(Path(tmp) / "build",
                                     {"app": [], "helper_import": [], "other": []})
            reply = build / ".cmake" / "api" / "v1" / "reply"
            (reply / "target-helper_import2.json").write_text(json.dumps({
                "name": "helper_import", "id": "helper_import::@def",
                "type": "INTERFACE_LIBRARY"}), encoding="utf-8")
            model = json.loads((reply / "codemodel-v2-x.json").read_text(encoding="utf-8"))
            model["configurations"][0]["targets"].append(
                {"name": "helper_import", "id": "helper_import::@def",
                 "jsonFile": "target-helper_import2.json"})
            (reply / "codemodel-v2-x.json").write_text(json.dumps(model), encoding="utf-8")
            graph = lcc.Graph.from_codemodel(build, tsv)
        self.assertIn("helper_import", graph.edges["app"])
        self.assertIn("helper_import", graph.opaque)

    def test_opaque_stays_for_a_second_consumer_when_one_consumer_resolved_the_name(self) -> None:
        tsv = ("app\tSTATIC_LIBRARY\thelper_import\t\t\thelper_import\n"
               "other\tSTATIC_LIBRARY\thelper_import\t\t\thelper_import\n"
               "helper_import\tIMPORTED_DIRECTORY_SCOPED\t\t\t\t\n")
        with tempfile.TemporaryDirectory() as tmp:
            build = self.write_model(Path(tmp) / "build",
                                     {"app": [], "helper_import": [], "other": []})
            reply = build / ".cmake" / "api" / "v1" / "reply"
            (reply / "target-helper_import2.json").write_text(json.dumps({
                "name": "helper_import", "id": "helper_import::@def",
                "type": "INTERFACE_LIBRARY"}), encoding="utf-8")
            app = json.loads((reply / "target-app.json").read_text(encoding="utf-8"))
            app["linkLibraries"] = [{"id": "helper_import::@abc"}]
            (reply / "target-app.json").write_text(json.dumps(app), encoding="utf-8")
            model = json.loads((reply / "codemodel-v2-x.json").read_text(encoding="utf-8"))
            model["configurations"][0]["targets"].append(
                {"name": "helper_import", "id": "helper_import::@def",
                 "jsonFile": "target-helper_import2.json"})
            (reply / "codemodel-v2-x.json").write_text(json.dumps(model), encoding="utf-8")
            graph = lcc.Graph.from_codemodel(build, tsv)
        self.assertIn("helper_import", graph.opaque)
        unresolved: list[str] = []
        lcc.find_paths(graph, "other", ["pulp-canvas"], set(), unresolved, [])
        self.assertIn("helper_import", unresolved)

    def test_bare_system_word_on_a_native_only_node_is_not_unresolved(self) -> None:
        tsv = ("app\tSTATIC_LIBRARY\tnative_only\t\t\tnative_only\n"
               "native_only\tSTATIC_LIBRARY\tz\t\t\t\n")
        with tempfile.TemporaryDirectory() as tmp:
            build = self.write_model(Path(tmp) / "build", {"app": []})
            graph = lcc.Graph.from_codemodel(build, tsv)
            unresolved: list[str] = []
            lcc.find_paths(graph, "app", ["pulp-canvas"], set(), unresolved, [])
        self.assertEqual(unresolved, [])

    def test_native_malformed_record_stays_inconclusive_beside_a_model(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            build = self.write_model_with_sources(Path(tmp) / "build", "app", [])
            graph = lcc.Graph.from_codemodel(build, "app\tSTATIC_LIBRARY\n")
        self.assertTrue(graph.malformed)


if __name__ == "__main__":
    unittest.main()
