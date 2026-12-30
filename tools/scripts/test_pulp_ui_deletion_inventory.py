"""Static deletion inventory contract."""

import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from io import StringIO
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

from pulp_ui_deletion_inventory import (
    LEDGER,
    ROOT,
    canvas_removal_readiness,
    inventory,
    main,
    render_json,
    render_summary,
    view_removal_readiness,
)

# The test list selects this test on a change to the root file (script_test_inputs.py).
DECLARED_SCRIPT_INPUTS = ("CMakeLists.txt", "pulp.lock")


LEGACY_ROWS = {
    "core/canvas", "core/render", "core/view", "core/view/js",
    "core/timeline_view", "tools/import-design", "tools/design-ab", "tools/design",
}
NEW_ROWS = {
    "core/timeline_editor": "kept_in_pulp",
    "core/timeline_agent_view": "kept_in_pulp",
    "core/native-components": "kept_in_pulp",
    "core/editor_bridge": "kept_in_pulp",
    "core/authoring_capsule": "kept_in_pulp",
    "core/scene": "blocks_deletion",
    "tools/scene3d": "blocks_deletion",
    "inspect": "unclassified",
    "integrations/pulp-native": "blocks_deletion",
    "apple": "unclassified",
    "tools/figma-plugin": "moves_to_vellum",
    "tools/import-validation": "moves_to_vellum",
    "tools/figma-import": "moves_to_vellum",
    "packages/pulp-import-ir": "moves_to_vellum",
    "tools/ui-build": "moves_to_vellum",
    "tools/harness/visual": "moves_to_vellum",
    "examples": "becomes_forwarder",
    "integrations/legacy-platform-hosts": "deleted_with_it",
    "integrations/pulp-vellum": "kept_in_pulp",
}


class _Sink:
    def __init__(self, text):
        self.text = text

    def write(self, data):
        self.text.write(data.decode("utf-8"))


# A committed summary would change in nearly every UI pull request and conflict
# whenever main moved, so it is generated on demand and must stay untracked.
UNTRACKED_SUMMARY = "docs/status/pulp-ui-deletion-inventory-summary.json"


def summary_of(root):
    document = inventory(root)
    full = render_json(document).encode("utf-8")
    return json.loads(render_summary(document, full)), full


class DeletionInventoryTest(unittest.TestCase):
    def test_unrelated_core_ui_ownership_named_consumer_is_retained(self):
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, {
                "core/view/include/pulp/view/panel.hpp": "#pragma once\n",
                "tools/fixture/core_ui_ownership.py": "from pathlib import Path\n"
                    "Path('core/view/include/pulp/view/panel.hpp')\n",
            })
            document = inventory(root)
            self.assertTrue(any(row["path"] == "tools/fixture/core_ui_ownership.py"
                                for rows in document["subsystems"].values() for row in rows))

    def test_cli_inventory_and_summary_agree(self):
        script = ROOT / "tools/scripts/pulp_ui_deletion_inventory.py"
        # Each CLI run scans the whole tree (about 27 s), so the two run side by side: the
        # test then costs one scan of wall time, not two, and stays well inside the 120 s gate limit.
        full_run = subprocess.Popen([sys.executable, str(script)], cwd=ROOT, stdout=subprocess.PIPE)
        summary_run = subprocess.Popen([sys.executable, str(script), "--summary"], cwd=ROOT, stdout=subprocess.PIPE)
        full, _ = full_run.communicate()
        summary_bytes, _ = summary_run.communicate()
        self.assertEqual((full_run.returncode, summary_run.returncode), (0, 0))
        summary = json.loads(summary_bytes)
        data = json.loads(full)
        self.assertEqual(summary["full_inventory_sha256"], hashlib.sha256(full).hexdigest())
        self.assertEqual(summary_bytes.decode("utf-8"), render_summary(data, full))
        self.assertEqual(summary["generate_summary"],
                         "python3 tools/scripts/pulp_ui_deletion_inventory.py --summary")
        self.assertEqual(data["schema_version"], 1)
        self.assertEqual(set(data["subsystems"]), LEGACY_ROWS | NEW_ROWS.keys())
        self.assertEqual(set(summary["subsystems"]) | set(summary["path_classification"]),
                         LEGACY_ROWS | NEW_ROWS.keys() | {"core/render (retained)"})
        for owner in ("core/editor_bridge", "core/timeline_editor"):
            self.assertTrue(summary["path_classification"][owner]["kept_in_pulp"])
        for owner, entries in data["subsystems"].items():
            with self.subTest(owner=owner):
                if owner in LEGACY_ROWS:
                    self.assertTrue(entries)
                self.assertEqual(summary["subsystems"][owner]["consumer_edges"], len(entries))
                for entry in entries:
                    self.assertTrue((ROOT / entry["path"]).is_file(), entry)

    def test_summary_is_not_committed(self):
        # A checked-in copy of a whole-tree digest is a merge conflict for every
        # concurrent UI change; keep it generated.
        tracked = subprocess.run(["git", "cat-file", "-e", f":{UNTRACKED_SUMMARY}"],
                                 cwd=ROOT, capture_output=True, text=True, encoding="utf-8")
        self.assertNotEqual(tracked.returncode, 0, f"{UNTRACKED_SUMMARY} is tracked again")
        self.assertFalse((ROOT / UNTRACKED_SUMMARY).exists())
        # Control: the same probe sees a file that is tracked.
        control = subprocess.run(["git", "cat-file", "-e", f":{LEDGER}"],
                                 cwd=ROOT, capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(control.returncode, 0, control.stderr)

    def test_summary_tracks_counts_and_rejects_same_count_drift(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            host = "integrations/legacy-platform-hosts/win"
            files = {
                LEDGER: "",
                "core/view/include/pulp/view/panel.hpp": "#pragma once\n",
                f"{host}/editor.cpp": "#include <pulp/view/panel.hpp>\n",
                f"{host}/editor.ico": "",
            }
            for name, contents in files.items():
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(contents, encoding="utf-8")
            subprocess.run(["git", "init", "-q", str(root)], check=True)
            subprocess.run(["git", "add", "--", *files], cwd=root, check=True)

            out = StringIO()
            with patch("pulp_ui_deletion_inventory.ROOT", root), patch.object(
                sys, "argv", ["pulp_ui_deletion_inventory.py", "--summary"]
            ), patch.object(sys, "stdout", SimpleNamespace(buffer=_Sink(out))):
                self.assertEqual(main(), 0)
            summary, _ = summary_of(root)
            self.assertEqual(json.loads(out.getvalue()), summary)
            self.assertFalse((root / UNTRACKED_SUMMARY).exists())
            self.assertEqual(summary["subsystems"]["core/view"], {
                "deletion_paths": 1, "consumer_edges": 2, "blocking_edges": 2,
            })
            self.assertEqual(summary["consumer_edges_by_platform"]["windows-x64"], 2)
            self.assertEqual(summary["consumer_edges_by_platform"]["windows-arm64"], 2)
            self.assertEqual(summary["consumer_edges_by_platform"]["linux-x64"], 0)
            self.assertEqual(summary["legacy_host_deletion_paths_by_platform"]["windows-x64"], 2)
            self.assertEqual(inventory(root)["legacy_host_deletion_paths"]["win"],
                             [f"{host}/editor.cpp", f"{host}/editor.ico"])

            subprocess.run(["git", "mv", f"{host}/editor.ico", f"{host}/renamed.ico"],
                           cwd=root, check=True)
            refreshed, _ = summary_of(root)
            self.assertNotEqual(summary.pop("full_inventory_sha256"),
                                refreshed.pop("full_inventory_sha256"))
            self.assertEqual(summary, refreshed)

    def test_distinguishes_links_includes_and_retained_device_api(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            files = {
                LEDGER: '''
set(PULP_VELLUM_IN_TREE_TEST_RETIREMENT_REASONS "pulp-ui|retired|legacy UI")
set(PULP_VELLUM_IN_TREE_RETIRED_TESTS "pulp-test-painted|pulp-ui")
''',
                "core/view/CMakeLists.txt": '''
add_library(pulp-view)
add_library(pulp::view ALIAS pulp-view)
''',
                "core/view/include/pulp/view/panel.hpp": "#pragma once\n",
                "core/render/include/pulp/render/skia_surface.hpp": "#pragma once\n",
                "core/render/include/pulp/render/gpu_compute.hpp": "#pragma once\n",
                "core/view/js/web-compat.js": "void 0;\n",
                "test/CMakeLists.txt": '''
set(ui_libs "$<BUILD_INTERFACE:Pulp::view>" pulp::gpu-device)
pulp_add_test_suite(pulp-test-painted LIBRARIES ${ui_libs})
# target_link_libraries(spurious_target PRIVATE pulp::view)
''',
                "test/test_painted.cpp": '''
#include <pulp/view/panel.hpp>
#include <pulp/render/skia_surface.hpp>
''',
                "core/audio/compute.cpp": "#include <pulp/render/gpu_compute.hpp>\n",
                "tools/runner/use.js": "load('../../core/view/js/web-compat.js');\n",
            }
            for name, contents in files.items():
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(contents, encoding="utf-8")
            subprocess.run(["git", "init", "-q", str(root)], check=True)
            subprocess.run(["git", "add", "--", *files], cwd=root, check=True)
            data = inventory(root)["subsystems"]

        links = [row for row in data["core/view"] if row["kind"] == "cmake_link"]
        self.assertEqual([(row["target"], row["references"], row["disposition"]) for row in links],
                         [("pulp-test-painted", ["Pulp::view"], "deleted_with_it")])
        includes = [row for row in data["core/render"] if row["kind"] == "include"]
        self.assertEqual([(row["path"], row["references"]) for row in includes],
                         [("test/test_painted.cpp", ["pulp/render/skia_surface.hpp"])])
        self.assertTrue(any(row["path"] == "tools/runner/use.js" for row in data["core/view/js"]))

    @staticmethod
    def _repo(directory, files):
        root = Path(directory)
        files = {LEDGER: "", **files}
        for name, contents in files.items():
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(contents, encoding="utf-8")
        subprocess.run(["git", "init", "-q", str(root)], check=True)
        subprocess.run(["git", "add", "--", *files], cwd=root, check=True)
        return root

    def test_dispositions_on_controlled_fixtures(self):
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, {
                "core/view/include/pulp/view/panel.hpp": "#pragma once\n",
                "core/view/src/script_inspector_bridge.cpp": "#include <pulp/view/panel.hpp>\n",
                "inspect/CMakeLists.txt": "add_library(pulp-inspect-runtime-eval "
                                          "script_inspector_bridge.cpp)\n",
                "integrations/legacy-platform-hosts/win/editor.cpp": "#include <pulp/view/panel.hpp>\n",
                "integrations/legacy-platform-hosts/web/src/ui.cpp": "#include <pulp/view/panel.hpp>\n",
            })
            rows = inventory(root)["subsystems"]["core/view"]
        by_path = {}
        for row in rows:
            by_path.setdefault(row["path"], row)
        self.assertEqual(by_path["inspect/CMakeLists.txt"]["disposition"], "becomes_forwarder")
        self.assertEqual(by_path["integrations/legacy-platform-hosts/win/editor.cpp"]["platforms"],
                         ["windows-x64", "windows-arm64"])
        self.assertEqual(by_path["integrations/legacy-platform-hosts/win/editor.cpp"]["disposition"],
                         "blocks_deletion")
        self.assertEqual(by_path["integrations/legacy-platform-hosts/web/src/ui.cpp"]["disposition"],
                         "deleted_with_it")
        # The bridge is consumed by inspect's relocated runtime copy (f1).
        self.assertEqual(by_path["core/view/src/script_inspector_bridge.cpp"]["disposition"],
                         "moves_to_vellum")

    def test_mac_plugin_host_view_and_canvas_edges_are_forwarders(self):
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, {
                "core/view/include/pulp/view/panel.hpp": "#pragma once\n",
                "core/canvas/include/pulp/canvas/cg_canvas.hpp": "#pragma once\n",
                "core/view/platform/mac/plugin_view_host_mac.mm": (
                    "#include <pulp/view/panel.hpp>\n"
                    "#include <pulp/canvas/cg_canvas.hpp>\n"
                ),
            })
            document = inventory(root)
        view_rows = document["subsystems"]["core/view"]
        canvas_rows = document["subsystems"]["core/canvas"]
        self.assertTrue(view_rows)
        self.assertTrue(canvas_rows)
        self.assertTrue(all(row["disposition"] == "becomes_forwarder"
                            for row in view_rows + canvas_rows))

    def test_retained_renderer_include_of_2d_candidate_is_reported(self):
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, {
                "core/render/include/pulp/render/skia_surface.hpp": "#pragma once\n",
                "core/render/src/gpu_pass.cpp": "#include <pulp/render/skia_surface.hpp>\n",
                "core/render/src/render_loop.cpp": "#include <pulp/render/skia_surface.hpp>\n",
                # pulp-render still builds the GPU pass, so it is retained.
                "core/render/CMakeLists.txt": "add_library(pulp-render src/gpu_pass.cpp src/render_loop.cpp)\n",
            })
            rows = inventory(root)["subsystems"]["core/render"]
        includes = {row["path"]: row for row in rows if row["kind"] == "include"}
        self.assertEqual(set(includes), {"core/render/src/gpu_pass.cpp"})
        self.assertEqual(includes["core/render/src/gpu_pass.cpp"]["disposition"], "blocks_deletion")

    def test_render_disposition_follows_port_and_relocation_evidence(self):
        pass_stems = ("draco_decoder", "ktx2_decoder", "gpu_pass", "gpu_pass_internal",
                      "gpu_readback", "gpu_readback_layout")
        wgsl_stems = ("wgsl_compile", "wgsl_diagnostics")
        renderer_stems = ("renderer3d", "renderer3d_internal", "renderer3d_probe", "renderer3d_scene")
        header_dir = "core/render/include/pulp/render"
        files = {f"{header_dir}/{stem}.hpp": "#pragma once\n"
                 for stem in (*pass_stems, *wgsl_stems, *renderer_stems, "skia_surface")}
        fixture_groups = ((pass_stems, 29), (wgsl_stems, 6), (renderer_stems, 30))
        for stems, count in fixture_groups:
            for index in range(count):
                stem = stems[index % len(stems)]
                reference = (f"{header_dir}/{stem}.hpp" if index % 2
                             else f"pulp/render/{stem}.hpp")
                files[f"test/fixtures/{stems[0]}_{index}.json"] = json.dumps({"path": reference})
        def render_cmake(gpu=True, wgsl=True, renderer3d=True, probes="pulp::render"):
            built = [*(pass_stems if gpu else ()), *(wgsl_stems if wgsl else ()),
                     *(("renderer3d", "renderer3d_scene") if renderer3d else ())]
            return ("add_library(pulp-render " + " ".join(f"src/{stem}.cpp" for stem in built) + ")\n"
                    "add_library(pulp::render ALIAS pulp-render)\n"
                    "add_executable(pulp-renderer3d-probe src/renderer3d_probe.cpp)\n"
                    f"target_link_libraries(pulp-renderer3d-probe PRIVATE {probes})\n"
                    f"target_link_libraries(pulp-scene3d-inspect-native PRIVATE {probes})\n")

        files["core/render/CMakeLists.txt"] = render_cmake()
        for index, platform in enumerate(("ios", "ios", "linux", "win")):
            files[f"integrations/legacy-platform-hosts/{platform}/src/host_{index}.mm"] = (
                "#include <pulp/render/skia_surface.hpp>\n"
            )
        files["core/view/platform/mac/plugin_view_host_mac.mm"] = (
            "#include <pulp/render/skia_surface.hpp>\n"
        )

        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, files)

            def stage(path, contents):
                (root / path).parent.mkdir(parents=True, exist_ok=True)
                (root / path).write_text(contents, encoding="utf-8")
                subprocess.run(["git", "add", "--", path], cwd=root, check=True)

            def check_counts(blocking, retained):
                document = inventory(root)
                rows = document["subsystems"]["core/render"]
                blocks = [row for row in rows if row["disposition"] == "blocks_deletion"]
                self.assertEqual((len(blocks), sum(row["consumer"] != "platform_host"
                                 and row["path"] != "core/view/platform/mac/plugin_view_host_mac.mm"
                                 for row in blocks)), (blocking, retained))
                for row in rows:
                    if row.get("target") or row["path"].startswith("test/fixtures/"):
                        self.assertNotEqual(row["disposition"], "becomes_forwarder", row)
                return document

            check_counts(72, 67)
            # A tracked claim of the migration releases nothing; only the build does (13786-r1-f1).
            for marker in ("gpu-pass-ported", "wgsl-relocated", "renderer3d-consumers-relocated"):
                stage(f".github/pulp-ui-deletion/{marker}", "verified\n")
            check_counts(72, 67)
            stage("core/render/CMakeLists.txt", render_cmake(gpu=False))
            check_counts(43, 38)
            # WGSL dropped from core/render but built nowhere else has not relocated.
            stage("core/render/CMakeLists.txt", render_cmake(gpu=False, wgsl=False))
            check_counts(43, 38)
            stage("tools/wgsl/CMakeLists.txt",
                  "add_library(pulp-wgsl src/wgsl_compile.cpp src/wgsl_diagnostics.cpp)\n")
            document = check_counts(37, 32)
            # A CMake file the lexer cannot read is not evidence that WGSL left core/render.
            broken = "tools/legacy-render/CMakeLists.txt"
            stage(broken, "add_library(pulp-render-extra src/wgsl_compile.cpp\n")
            self.assertIn(broken, inventory(root)["unparsed_cmake"])
            check_counts(43, 38)
            subprocess.run(["git", "rm", "-q", "--cached", "--", broken], cwd=root, check=True)
            document = check_counts(37, 32)
            self.assertIn(f"{header_dir}/gpu_pass.hpp", document["deletion_paths"]["core/render"])
            self.assertNotIn(f"{header_dir}/wgsl_diagnostics.hpp",
                             document["deletion_paths"]["core/render"])
            # Consumers on the Vellum renderer, while core/render still builds the legacy one:
            # the probes stop consuming pulp-render, and the renderer3d sources stay held.
            stage("core/render/CMakeLists.txt",
                  render_cmake(gpu=False, wgsl=False, probes="pulp-vellum-renderer3d"))
            check_counts(35, 30)
            # A probe that still links the legacy renderer keeps the hold.
            stage("core/render/CMakeLists.txt", render_cmake(
                gpu=False, wgsl=False, renderer3d=False, probes="pulp-vellum-renderer3d pulp::render"))
            check_counts(37, 32)
            stage("core/render/CMakeLists.txt", render_cmake(
                gpu=False, wgsl=False, renderer3d=False, probes="pulp-vellum-renderer3d"))
            document = check_counts(5, 0)
            self.assertIn(f"{header_dir}/renderer3d.hpp", document["deletion_paths"]["core/render"])
            # Building the GPU pass again brings every dependent hold back.
            stage("core/render/CMakeLists.txt", render_cmake(
                gpu=True, wgsl=False, renderer3d=False, probes="pulp-vellum-renderer3d"))
            check_counts(64, 59)

    def test_shared_source_is_not_deleted_with_a_retired_target(self):
        ledger = (
            'set(PULP_VELLUM_IN_TREE_TEST_RETIREMENT_REASONS "ui|retired|legacy UI")\n'
            'set(PULP_VELLUM_IN_TREE_RETIRED_TESTS "pulp-test-old|ui")\n'
        )
        files = {
            "core/view/include/pulp/view/panel.hpp": "#pragma once\n",
            "test/CMakeLists.txt": "add_executable(pulp-test-old shared.cpp only_old.cpp)\n"
                                   "add_executable(pulp-test-live shared.cpp)\n",
            "test/shared.cpp": "#include <pulp/view/panel.hpp>\n",
            "test/only_old.cpp": "#include <pulp/view/panel.hpp>\n",
            "other/shared.cpp": "#include <pulp/view/panel.hpp>\n",
            LEDGER: ledger,
        }
        with tempfile.TemporaryDirectory() as directory:
            rows = inventory(self._repo(directory, files))["subsystems"]["core/view"]
        include = {row["path"]: row["disposition"] for row in rows if row["kind"] == "include"}
        self.assertEqual(include["test/only_old.cpp"], "deleted_with_it")
        self.assertNotEqual(include["test/shared.cpp"], "deleted_with_it")
        self.assertNotEqual(include["other/shared.cpp"], "deleted_with_it")

    def test_set_target_properties_scans_only_link_property_values(self):
        files = {
            "core/view/CMakeLists.txt": "add_library(pulp-view)\n",
            "app/CMakeLists.txt": (
                "add_library(app)\nadd_library(other)\n"
                "set_target_properties(app PROPERTIES LINK_LIBRARIES other OUTPUT_NAME pulp-view)\n"
            ),
        }
        with tempfile.TemporaryDirectory() as directory:
            rows = inventory(self._repo(directory, files))["subsystems"]["core/view"]
        links = [row for row in rows if row["kind"] == "cmake_link"]
        self.assertEqual(links, [])

    def test_unresolved_condition_does_not_hide_local_link_list(self):
        files = {
            "core/view/CMakeLists.txt": "add_library(pulp-view)\n",
            "app/CMakeLists.txt": (
                "add_library(app)\nset(ui_libs pulp-view)\n"
                "target_link_libraries(app PRIVATE $<${enclosing_condition}:${ui_libs}>)\n"
            ),
        }
        with tempfile.TemporaryDirectory() as directory:
            rows = inventory(self._repo(directory, files))["subsystems"]["core/view"]
        self.assertTrue(any(row["kind"] == "cmake_link" and row["target"] == "app"
                            and row["references"] == ["pulp-view"] for row in rows), rows)

    def test_expanded_scope_classifies_paths_and_preserves_legacy_rows(self):
        files = {
            "core/view/include/pulp/view/panel.hpp": "#pragma once\n",
            "core/timeline_view/CMakeLists.txt": (
                "add_library(pulp-timeline-view)\n"
                "add_library(pulp::timeline-view ALIAS pulp-timeline-view)\n"
            ),
            "core/timeline_editor/CMakeLists.txt": (
                "add_library(pulp-timeline-editor)\n"
                "add_library(pulp::timeline-editor ALIAS pulp-timeline-editor)\n"
                "target_link_libraries(pulp-timeline-editor PUBLIC pulp::timeline pulp::timebase)\n"
            ),
            "core/timeline_agent_view/CMakeLists.txt": (
                "target_link_libraries(pulp-timeline-agent-view PUBLIC pulp::timeline pulp::runtime)\n"
            ),
            "core/editor_bridge/CMakeLists.txt": (
                "target_link_libraries(pulp-editor-bridge PUBLIC pulp::runtime)\n"
            ),
            "core/editor_bridge/include/pulp/view/editor_bridge.hpp": (
                "#if defined(PULP_EDITOR_BRIDGE_VIEW_ATTACHMENTS) && PULP_EDITOR_BRIDGE_VIEW_ATTACHMENTS\n"
                "#include <pulp/view/editor_bridge_attach.hpp>\n#endif\n"
            ),
            "core/view/include/pulp/view/editor_bridge_attach.hpp": "#pragma once\n",
            "core/authoring_capsule/CMakeLists.txt": (
                "target_link_libraries(pulp-authoring-capsule PUBLIC pulp::runtime PRIVATE pulp::audio)\n"
            ),
            "inspect/CMakeLists.txt": (
                "add_library(pulp-inspect-ui-runtime src/overlay.cpp)\n"
                "add_library(pulp-inspect-runtime src/shared.cpp src/control.cpp)\n"
                "target_sources(pulp-inspect-ui-runtime PRIVATE src/shared.cpp)\n"
                "target_link_libraries(pulp-inspect-ui-runtime PUBLIC pulp::view)\n"
                "target_link_libraries(pulp-inspect-runtime PUBLIC pulp::runtime)\n"
            ),
            "inspect/src/overlay.cpp": "#include <pulp/view/panel.hpp>\n",
            "inspect/src/control.cpp": "",
            "inspect/src/shared.cpp": "",
            "apple/Sources/PulpSwift/PulpViews.swift": "import SwiftUI\nstruct Editor: View {}\n",
            "apple/Sources/PulpSwift/PulpAudioSession.swift": "import AVFoundation\n",
            "apple/Package.swift": "import PackageDescription\n",
            "examples/timeline-plugin-proof/CMakeLists.txt": (
                "pulp_add_plugin(TimelinePluginProof FORMATS CLAP)\n"
                "target_link_libraries(TimelinePluginProof_Core INTERFACE pulp::timeline-editor pulp::timeline-view)\n"
            ),
            "examples/audio-only/CMakeLists.txt": (
                "pulp_add_plugin(AudioOnly FORMATS CLAP NO_EDITOR)\n"
                "target_link_libraries(AudioOnly_Core PRIVATE pulp::signal)\n"
            ),
            "tools/import-validation/validate.cpp": "#include <pulp/view/panel.hpp>\n",
            "tools/harness/verifier.py": "",
            "integrations/legacy-platform-hosts/win/include/pulp/view/legacy_peer.hpp": "#pragma once\n",
            "core/host/editor.cpp": "#include <pulp/view/legacy_peer.hpp>\n",
        }
        for owner in NEW_ROWS.keys() - {"examples", "apple", "inspect"}:
            files[owner + "/fixture.cpp"] = ""
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, files)
            document = inventory(root)
            header = root / "core/editor_bridge/include/pulp/view/editor_bridge.hpp"
            header.write_text("#include <pulp/view/editor_bridge_attach.hpp>\n", encoding="utf-8")
            unguarded = inventory(root)
        legacy = {section: {owner: document[section][owner] for owner in LEGACY_ROWS}
                  for section in ("subsystems", "deletion_paths")}
        fingerprint = hashlib.sha256(json.dumps(legacy, sort_keys=True).encode()).hexdigest()
        self.assertEqual(fingerprint, "3072ab436063b5d556949c0a6dddbc81a5f20cd5dd1d226c280c2b01178153c7")

        groups = document["path_classification"]
        self.assertIn("unclassified",
                      unguarded["path_classification"]["core/editor_bridge"]["paths_by_class"])
        summary = json.loads(render_summary(document, render_json(document).encode()))
        self.assertEqual(set(summary["subsystems"]), LEGACY_ROWS | NEW_ROWS.keys())
        for owner, category in NEW_ROWS.items():
            with self.subTest(owner=owner):
                self.assertTrue(groups[owner]["paths_by_class"][category])
                self.assertIn(category, summary["path_classification"][owner])
        self.assertEqual(groups["inspect"]["paths_by_class"]["moves_to_vellum"], ["inspect/src/overlay.cpp"])
        self.assertEqual(groups["inspect"]["paths_by_class"]["kept_in_pulp"], ["inspect/src/control.cpp"])
        self.assertIn("inspect/src/shared.cpp", groups["inspect"]["paths_by_class"]["unclassified"])
        self.assertEqual(groups["apple"]["paths_by_class"]["moves_to_vellum"],
                         ["apple/Sources/PulpSwift/PulpViews.swift"])
        self.assertEqual(groups["apple"]["paths_by_class"]["kept_in_pulp"],
                         ["apple/Sources/PulpSwift/PulpAudioSession.swift"])
        self.assertEqual(groups["examples"]["paths_by_class"]["becomes_forwarder"],
                         ["examples/timeline-plugin-proof/CMakeLists.txt"])
        self.assertNotIn("tools/harness/verifier.py", document["deletion_paths"]["tools/harness/visual"])
        self.assertEqual(document["deletion_paths"]["core/editor_bridge"], [])

    def test_dependency_classes_follow_observed_consumers(self):
        files = {
            "CMakeLists.txt": (
                "function(_pulp_configure_standalone_target target view_target)\n"
                "target_link_libraries(${target} PUBLIC SDL3::SDL3-static ${view_target})\n"
                "endfunction()\n"
                "_pulp_configure_standalone_target(pulp-standalone pulp::view)\n"
                "add_library(pulp-standalone-contract INTERFACE)\n"
            ),
            "core/canvas/CMakeLists.txt": (
                "target_link_libraries(pulp-canvas PUBLIC skia::skia PRIVATE yogacore)\n"
                "target_include_directories(pulp-canvas PRIVATE ${PULP_ROOT_DIR}/external/nanosvg)\n"
            ),
            "core/render/CMakeLists.txt": (
                "set(providers $<LINK_ONLY:skia::dawn> webgpu)\n"
                "target_link_libraries(pulp-gpu-device PRIVATE ${providers})\n"
                "target_link_libraries(pulp-render PRIVATE draco::draco)\n"
                "target_sources(pulp-render PRIVATE src/ktx2_decoder.cpp)\n"
            ),
            "core/view/CMakeLists.txt": (
                "set_target_properties(pulp-view-script PROPERTIES "
                "INTERFACE_LINK_LIBRARIES v8::v8 OUTPUT_NAME fastgltf::fastgltf)\n"
                "target_sources(pulp-view-script PRIVATE src/js_quickjs_engine.cpp)\n"
            ),
            "core/view/src/js_quickjs_engine.cpp": "#include <choc/javascript/choc_javascript_QuickJS.h>\n",
            "integrations/pulp-vellum/CMakeLists.txt": "target_link_libraries(pulp-vellum PUBLIC Vellum::Value)\n",
            "tools/import-design/jsx-runtime/package.json": '{"dependencies": {"react": "18.3.1"}}',
            "tools/local-ci/package.json": '{"dependencies": {"remotion": "4.0.513"}}',
            "tools/cli/gpu_probe/CMakeLists.txt": (
                'target_compile_definitions(pulp-gpu-probe PRIVATE ROOT="${threejs_SOURCE_DIR}")\n'
            ),
        }
        with tempfile.TemporaryDirectory() as directory:
            document = inventory(self._repo(directory, files))
        dependencies = document["dependencies"]
        self.assertEqual(set(dependencies), {
            "Skia", "Skia-bundled ICU", "Skia-bundled Dawn", "V8", "QuickJS", "Yoga",
            "SheenBidi", "msdfgen", "nanosvg", "Brotli", "WOFF2", "fonts", "SDL3",
            "React", "react-reconciler", "Babel", "esbuild", "css-tree", "TypeScript",
            "Remotion", "three.js", "DRACO", "fastgltf", "KTX2 decoder", "wgpu-native",
            "WebGPU-distribution", "vellum-sdk", "vellum-gpu-runtime", "vellum-rmlui-sdk",
        })
        for name, category, target in (
            ("Skia-bundled Dawn", "blocks_deletion", "pulp-gpu-device"),
            ("wgpu-native", "kept_in_pulp", "pulp-gpu-device"),
            ("DRACO", "blocks_deletion", "pulp-render"),
            ("KTX2 decoder", "blocks_deletion", "pulp-render"),
            ("V8", "moves_to_vellum", "pulp-view-script"),
            ("QuickJS", "moves_to_vellum", "pulp-view-script"),
            ("Yoga", "moves_to_vellum", "pulp-canvas"),
            ("nanosvg", "moves_to_vellum", "pulp-canvas"),
            ("vellum-sdk", "kept_in_pulp", "pulp-vellum"),
            ("React", "moves_to_vellum", ""),
            ("Remotion", "unclassified", ""),
            ("SDL3", "unclassified", "pulp-standalone"),
            ("three.js", "unclassified", "pulp-gpu-probe"),
        ):
            with self.subTest(name=name):
                self.assertEqual(dependencies[name]["class"], category, dependencies[name])
                self.assertEqual({row["target"] for row in dependencies[name]["consumers"]}, {target})
        self.assertEqual(dependencies["fastgltf"]["consumers"], [])
        self.assertEqual(dependencies["fastgltf"]["class"], "unclassified")

    def test_cutover_census_rejects_each_remaining_reference(self):
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, {
                "app/main.cpp": '#include <pulp/render/gpu_compute.hpp>\n',
                "app/CMakeLists.txt": "add_library(app main.cpp)\n",
            })

            def check(expected, **flags):
                out = StringIO()
                arg = "--census" if flags.get("report_only") else "--check-zero"
                with patch("pulp_ui_deletion_inventory.ROOT", root), patch.object(
                        sys, "argv", ["inventory", arg]), patch.object(sys, "stdout", out):
                    self.assertEqual(main(), expected)
                return json.loads(out.getvalue())

            def stage(path, source):
                (root / path).parent.mkdir(parents=True, exist_ok=True)
                (root / path).write_text(source, encoding="utf-8")
                subprocess.run(["git", "add", "--", path], cwd=root, check=True)

            subprocess.run(["git", "rm", "-q", "-f", "--", LEDGER], cwd=root, check=True)
            clean = check(0)
            self.assertEqual(set(clean["units"]), {"14", "15", "16", "17", "18"})
            self.assertTrue(all(unit["zero_references"] for unit in clean["units"].values()))

            route = LEDGER.rsplit("/", 1)[0]
            cases = (
                ("14", "app/legacy.cpp", '#include <pulp/render/skia_surface.hpp>\n',
                 "include", "pulp/render/skia_surface.hpp"),
                ("15", "app/legacy.cmake",
                 "add_library(legacy INTERFACE)\nset(backend pulp::view)\n"
                 "target_link_libraries(legacy INTERFACE $<LINK_ONLY:${backend}>)\n",
                 "cmake_target", "pulp::view"),
                ("16", "app/legacy.json", '{"entry":"../tools/import-validation/removed.py"}',
                 "path", "tools/import-validation/removed.py"),
                ("17", "app/legacy.cmake", f'include("${{CMAKE_CURRENT_LIST_DIR}}/../{route}/'
                 'PulpVellumUiInTreeTests.cmake")\n', "path", LEDGER),
                ("18", "app/legacy.cmake", "find_package(V8 REQUIRED)\n",
                 "configuration", "V8"),
            )
            for unit, path, source, kind, reference in cases:
                with self.subTest(unit=unit):
                    stage(path, source)
                    report = check(1)
                    self.assertEqual(report, check(0, report_only=True))
                    self.assertEqual({key for key, row in report["units"].items()
                                      if not row["zero_references"]}, {unit})
                    self.assertTrue(any(row["path"] == path and row["kind"] == kind
                                        and reference in row["references"]
                                        for row in report["units"][unit]["remaining_references"]))
                    subprocess.run(["git", "rm", "-q", "-f", "--", path], cwd=root, check=True)
                    self.assertEqual(check(0), clean)

            stage("app/broken.cmake", "add_library(unclosed")
            report = check(2)
            self.assertIn("app/broken.cmake", report["unparsed_cmake"])
            self.assertFalse(any(unit["zero_references"] for unit in report["units"].values()))

    def test_tool_roots_increment_and_recover(self):
        consumers = ("inspect/src/overlay.cpp", "examples/editor/plugin.cpp",
                     "tools/figma-plugin/src/main.ts", "tools/figma-import/convert.py",
                     "tools/import-validation/validate.py")
        files = {
            "inspect/CMakeLists.txt": (
                "add_library(pulp-inspect-ui-runtime src/overlay.cpp)\n"
                "target_link_libraries(pulp-inspect-ui-runtime PUBLIC pulp::view)\n"),
            "core/view/include/pulp/view/panel.hpp": "#pragma once\n",
            **dict.fromkeys(consumers, ""),
        }
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, files)

            def scan():
                return inventory(root, census=True)["units"]["15"]

            clean = scan()
            for path in consumers:
                with self.subTest(path=path):
                    source = ('#include <pulp/view/panel.hpp>\n' if path.endswith(".cpp")
                              else 'ref = "core/view/include/pulp/view/panel.hpp"\n')
                    (root / path).write_text(source, encoding="utf-8")
                    planted = scan()
                    self.assertEqual(sum(planted["counts"].values()), sum(clean["counts"].values()) + 1)
                    self.assertTrue(any(row["path"] == path for row in planted["remaining_references"]))
                    (root / path).write_text("", encoding="utf-8")
                    self.assertEqual(scan(), clean)

            validator = "tools/import-validation/validate.py"
            (root / validator).write_text('path = "tools/figma-import/convert.py"\n', encoding="utf-8")
            tools = inventory(root, census=True)["units"]["16"]
            self.assertTrue(any(row["path"] == validator and "tools/figma-import/convert.py" in
                                row["references"] for row in tools["remaining_references"]))

    @staticmethod
    def _removal_files(exported):
        receipt = json.dumps({"files": [{"pulp_path": path} for path in exported]})
        return {
            ".github/vellum-export-receipt/pin.json": json.dumps({
                "schema_version": 1, "receipt_path": ".github/vellum-export-receipt/receipt.json",
                "frozen_paths": exported, "receipt_sha256": hashlib.sha256(receipt.encode()).hexdigest(),
            }),
            ".github/vellum-export-receipt/receipt.json": receipt,
            "tools/scripts/core_ui_ownership.json": json.dumps({"schema_version": 1, "groups": []}),
            "tools/scripts/vellum_d3_units.json": json.dumps({"units": []}),
        }

    def test_packet_cmake_directory_expansion_and_build_scripts(self):
        packet = "core/view/widgets"
        parent = "core/view/CMakeLists.txt"
        definition = packet + "/CMakeLists.txt"
        client = "app/CMakeLists.txt"
        script = "tools/build.sh"
        files = {**self._removal_files([parent, definition]), parent: "", client: "", script: "",
                 definition: "set(name Widgets)\nadd_library(${name} INTERFACE)\n"}
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, files)
            for path, command, ref in (
                (parent, "add_subdirectory(widgets)", packet),
                (parent, "set(sub widgets)\nadd_subdirectory(${sub} out)", packet),
                (parent, "add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/widgets)", packet),
                (client, "target_link_libraries(client PRIVATE Widgets)", "Widgets"),
                (script, "cmake --build out --target Widgets", "Widgets"),
            ):
                with self.subTest(command=command):
                    (root / path).write_text(command + "\n", encoding="utf-8")
                    report = view_removal_readiness(root, packet)
                    self.assertFalse(report["ready"])
                    self.assertTrue(any(r["path"] == path and ref in r["references"]
                                        for r in report["remaining_references"]))
                    if path == parent:
                        self.assertFalse(view_removal_readiness(root, definition)["ready"])
                    (root / path).write_text("", encoding="utf-8")
                    self.assertTrue(view_removal_readiness(root, packet)["ready"])

    def test_single_file_packet_resolves_parent_cmake_target(self):
        source = "core/view/widgets/panel.cpp"
        parent = "core/view/CMakeLists.txt"
        client = "app/CMakeLists.txt"
        files = {
            **self._removal_files([source]),
            source: "",
            parent: "add_library(Widgets widgets/panel.cpp)\n",
            client: "add_dependencies(client Widgets)\n",
        }
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, files)
            report = view_removal_readiness(root, source)
            self.assertFalse(report["ready"])
            self.assertEqual(report["remaining_references"][0]["references"], ["Widgets"])

    def test_platform_blockers_see_internal_hosts_but_not_an_unrelated_link(self):
        host = "core/view/platform/mac/plugin_view_host_mac.mm"
        header = "core/view/include/pulp/view/panel.hpp"
        unused = "core/view/src/unused.cpp"
        files = {**self._removal_files([host, header, unused]), host: "", header: "", unused: "",
                 "inspect/CMakeLists.txt": "target_link_libraries(inspector PUBLIC pulp::view)\n"}
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, files)
            with self.subTest("unrelated link"):
                self.assertTrue(view_removal_readiness(root, unused)["ready"])
                self.assertTrue(canvas_removal_readiness(root)["ready"])
            (root / host).write_text("#include <pulp/view/panel.hpp>\n", encoding="utf-8")
            for report in (canvas_removal_readiness(root), view_removal_readiness(root, unused)):
                self.assertFalse(report["ready"])
                self.assertEqual([edge["path"] for edge in report["platform_ui_edges"]], [host])
            self.assertFalse(inventory(root, census=True)["units"]["15"]["zero_references"])
            (root / host).write_text("", encoding="utf-8")
            (root / "inspect/CMakeLists.txt").write_text(
                "set(host pulp-jni)\ntarget_link_libraries(${host} PRIVATE pulp::view)\n", encoding="utf-8")
            self.assertEqual(canvas_removal_readiness(root)["platform_ui_edges"][0]["target"], "pulp-jni")

    def test_retained_attachment_is_a_consumer_in_both_reports(self):
        kept = "core/view/include/pulp/view/editor_bridge_attach.hpp"
        old = "core/view/include/pulp/view/panel.hpp"
        files = {
            **self._removal_files([old]), old: "", kept: "#include <pulp/view/panel.hpp>\n",
            "tools/scripts/core_ui_ownership.json": json.dumps({"schema_version": 1, "groups": [{
                "id": "attachment", "owner": "stays_in_pulp", "paths": [kept],
                "reason": "Public bridge attachment", "needs_relocation": True,
            }]}),
            "tools/scripts/vellum_d3_units.json": json.dumps({"units": [{"pulp_kept": {"files": [kept]}}]}),
        }
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, files)
            full = inventory(root)
            self.assertNotIn(kept, full["deletion_paths"]["core/view"])
            census = inventory(root, census=True)["units"]["15"]
            for rows in (full["subsystems"]["core/view"], census["remaining_references"]):
                with self.subTest(rows=rows):
                    self.assertTrue(any(row["path"] == kept and row["kind"] == "include"
                                        and "pulp/view/panel.hpp" in row["references"] for row in rows))
            self.assertFalse(census["zero_references"])

    def test_unit_suppression_requires_a_known_common_tool(self):
        consumer = "tools/import-validation/probe.cpp"
        files = {
            "inspect/CMakeLists.txt": "add_library(pulp-inspect-ui-runtime src/overlay.hpp "
                                      "include/pulp/inspect/ui.hpp)\n"
                                      "target_link_libraries(pulp-inspect-ui-runtime PUBLIC pulp::view)\n",
            "inspect/src/overlay.hpp": "",
            "inspect/include/pulp/inspect/ui.hpp": '#include "overlay.hpp"\n',
            "tools/import-validation/CMakeLists.txt":
                "target_link_libraries(check PRIVATE pulp::timeline-view pulp::inspect-ui-runtime)\n",
            consumer: '#include "overlay.hpp"\n#include <pulp/inspect/ui.hpp>\n',
            "tools/import-validation/check.sh": "pulp import-design --help\npulp-import-design --help\n",
            "tools/import-design/check.sh": "pulp import-design --help\npulp-import-design --help\n",
        }
        with tempfile.TemporaryDirectory() as directory:
            rows = inventory(self._repo(directory, files), census=True)["units"]["16"]["remaining_references"]
            for ref in ("pulp import-design", "pulp-import-design", "pulp::timeline-view",
                        "pulp::inspect-ui-runtime", "overlay.hpp", "pulp/inspect/ui.hpp"):
                with self.subTest(ref=ref):
                    self.assertTrue(any(row["path"].startswith("tools/import-validation/") and
                                        ref in row["references"] for row in rows))
            self.assertFalse(any(r["path"] == "tools/import-design/check.sh" for r in rows))
            self.assertFalse(any(r["path"] == "inspect/include/pulp/inspect/ui.hpp" for r in rows))

    def test_workflow_flag_quoting_preserves_hashes_and_removes_comments(self):
        workflow = ".github/workflows/build.yml"
        key = "PULP_UI_FROM_VELLUM_IN_TREE"
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, {**self._removal_files([]), workflow: ""})
            for command, expected in (
                (f'-DLABEL="build #1" -D{key}=OFF', "legacy"),
                (f"-DLABEL='build #1' -D'{key}':BOOL=OFF", "legacy"),
                (f'-D"{key}"=OFF', "legacy"),
                (f"-D'{key}:BOOL'='FALSE'", "legacy"),
                (f'-D"{key}"=$mode', "unresolved"),
                (f'-D{key}:BOOL', "unresolved"),
                (f'-D{key}=', "unresolved"),
                (f'-D{key}=ON # -D{key}=OFF', "clean"),
                (f"-D{key}='ON' # disabled -D{key}=$mode", "clean"),
            ):
                with self.subTest(command=command):
                    (root / workflow).write_text("run: cmake " + command + "\n", encoding="utf-8")
                    report = canvas_removal_readiness(root)
                    self.assertEqual(report["ready"], expected == "clean")
                    self.assertEqual(report["legacy_workflows"], [workflow] if expected == "legacy" else [])
                    self.assertEqual(report["unresolved_workflows"], [workflow] if expected == "unresolved" else [])

    def test_packet_suffix_never_overrides_a_local_file(self):
        source = "core/view/src/panel.cpp"
        header = "core/view/src/panel.hpp"
        files = {
            **self._removal_files([source, header]), source: "", header: "",
            "app/CMakeLists.txt": "add_library(client src/panel.cpp)\n",
            "app/src/panel.cpp": '#include "panel.hpp"\n', "app/src/panel.hpp": "",
            "test/probe.cpp": "",
        }
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, files)
            for path in (source, header):
                with self.subTest(path=path):
                    self.assertTrue(view_removal_readiness(root, path)["ready"])
            (root / "test/probe.cpp").write_text('#include "panel.hpp"\n', encoding="utf-8")
            ambiguous = view_removal_readiness(root, header)
            self.assertFalse(ambiguous["ready"])
            self.assertEqual(ambiguous["remaining_references"], [])
            self.assertEqual([r["path"] for r in ambiguous["ambiguous_references"]], ["test/probe.cpp"])
            (root / "test/probe.cpp").write_text('#include "../core/view/src/panel.hpp"\n', encoding="utf-8")
            resolved = view_removal_readiness(root, header)
            self.assertFalse(resolved["ready"])
            self.assertEqual(resolved["ambiguous_references"], [])
            self.assertEqual([r["path"] for r in resolved["remaining_references"]], ["test/probe.cpp"])

    def test_canvas_removal_checks_indirect_platforms_and_missing_sources(self):
        path = "core/canvas/src/canvas.cpp"
        files = {**self._removal_files([path]), path: "// exported\n"}
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, files)
            pin_path = root / ".github/vellum-export-receipt/pin.json"
            pin = json.loads(pin_path.read_bytes())
            receipt = root / pin["receipt_path"]
            digest = pin.pop("receipt_sha256")
            pin_path.write_text(json.dumps(pin), encoding="utf-8")
            no_digest = canvas_removal_readiness(root)
            self.assertFalse(no_digest["ready"])
            self.assertIn("digest", no_digest["unpinned_export_sources"][0])
            pin["receipt_sha256"] = digest
            pin_path.write_text(json.dumps(pin), encoding="utf-8")
            self.assertTrue(canvas_removal_readiness(root)["ready"])
            receipt.write_text('{"files":[]}', encoding="utf-8")
            stale = canvas_removal_readiness(root)
            self.assertFalse(stale["ready"])
            self.assertIn("digest", stale["unpinned_export_sources"][0])
            receipt.write_text(files[pin["receipt_path"]], encoding="utf-8")
            subprocess.run(["git", "rm", "-q", "-f", "--", path], cwd=root, check=True)
            missing = canvas_removal_readiness(root)
            self.assertFalse(missing["ready"])
            self.assertEqual(missing["missing_export_sources"], [path])

        for consumer, source, reason in (
            ("integrations/legacy-platform-hosts/linux/host.cpp",
             "#include <pulp/view/panel.hpp>", "platform UI edges remain"),
            ("platform/CMakeLists.txt", "target_link_libraries(host PRIVATE pulp::canvas)",
             "Canvas/2D references remain"),
            ("platform/CMakeLists.txt", "if(", "unparsed CMake"),
            (".github/workflows/build.yml", "run: cmake -DPULP_UI_FROM_VELLUM_IN_TREE:BOOL=OFF .",
             "workflows still request"),
            ("pulp.lock", "{}", "cannot determine release UI modes"),
        ):
            with self.subTest(consumer=consumer), tempfile.TemporaryDirectory() as directory:
                root = self._repo(directory, {**files, consumer: source})
                report = canvas_removal_readiness(root)
                self.assertFalse(report["ready"])
                self.assertIn(reason, " ".join(report["problems"]))

    def test_canvas_removal_refuses_unowned_sources_even_with_matching_digest(self):
        path = "core/canvas/src/omitted.cpp"
        files = {**self._removal_files([]), path: "// missing from receipt\n"}
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, files)
            omitted = canvas_removal_readiness(root)
            self.assertFalse(omitted["ready"])
            self.assertIn("no owner: " + path, " ".join(omitted["problems"]))
            self.assertEqual(omitted["unpinned_export_sources"], [])
            subprocess.run(["git", "rm", "-q", "-f", "--", "tools/scripts/core_ui_ownership.json"],
                           cwd=root, check=True)
            unknown = canvas_removal_readiness(root)
            self.assertFalse(unknown["ready"])
            self.assertIn("cannot determine UI ownership", " ".join(unknown["problems"]))

    def test_removal_refuses_unresolved_workflow_modes(self):
        path = ".github/workflows/build.yml"
        explicit = "run: cmake -DPULP_UI_FROM_VELLUM_IN_TREE=ON .\n"
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, {**self._removal_files([]), path: explicit})
            self.assertTrue(canvas_removal_readiness(root)["ready"])
            for mode in ("$ui_mode", '"$UI"', "$" + "{{ matrix.ui }}"):
                (root / path).write_text(explicit.replace("=ON", "=" + mode), encoding="utf-8")
                report = canvas_removal_readiness(root)
                self.assertFalse(report["ready"])
                self.assertEqual(report["unresolved_workflows"], [path])

    def test_view_removal_finds_private_include_suffixes(self):
        header = "core/view/src/widgets/panel.hpp"
        files = {
            **self._removal_files([header]), header: "#pragma once\n",
            "test/CMakeLists.txt": "target_include_directories(probe PRIVATE ../core/view/src)\n",
            "test/probe.cpp": "",
        }
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, files)
            self.assertTrue(view_removal_readiness(root, header)["ready"])
            (root / "test/probe.cpp").write_text('#include "widgets/panel.hpp"\n', encoding="utf-8")
            report = view_removal_readiness(root, header)
            self.assertFalse(report["ready"])
            self.assertEqual(report["remaining_references"][0]["references"], ["widgets/panel.hpp"])

    def test_removal_uses_release_recipe_and_lock_together(self):
        from pulp_ui_removal import LOCK, MATRIX
        from release_build_matrix import runner_platform

        platform = runner_platform("macOS", "ARM64")
        matrix = {
            "platforms": [platform], "ui_from_vellum_platforms": [platform],
            "contract_floor": "1.0.0", "pulp_library_stems": ["pulp-audio"],
            "platform_library_stems": {}, "common_sdk_members": [],
            "platform_sdk_members": {platform: ["AudioUnit"]},
        }
        lock = (ROOT / LOCK).read_text(encoding="utf-8")
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, {**self._removal_files([]), MATRIX: json.dumps(matrix),
                                          LOCK: lock})
            control = canvas_removal_readiness(root)
            self.assertTrue(control["ready"], control["problems"])
            matrix["ui_from_vellum_platforms"] = []
            (root / MATRIX).write_text(json.dumps(matrix), encoding="utf-8")
            blocked = canvas_removal_readiness(root)
            self.assertFalse(blocked["ready"])
            self.assertEqual(blocked["legacy_release_platforms"], [platform])
            (root / LOCK).write_text("{}", encoding="utf-8")
            matrix["ui_from_vellum_platforms"] = [platform]
            (root / MATRIX).write_text(json.dumps(matrix), encoding="utf-8")
            self.assertFalse(canvas_removal_readiness(root)["ready"])

    def test_view_removal_tracks_targets_and_unreadable_ownership(self):
        path = "core/view/widgets/CMakeLists.txt"
        client = "test/CMakeLists.txt"
        files = {**self._removal_files([path]),
                 path: "add_library(Widgets INTERFACE)\n", client: ""}
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, files)
            prefix = "core/view/widgets"
            self.assertTrue(view_removal_readiness(root, prefix)["ready"])
            (root / client).write_text("add_dependencies(example Widgets)\n", encoding="utf-8")
            blocked = view_removal_readiness(root, prefix)
            self.assertFalse(blocked["ready"])
            self.assertEqual(blocked["remaining_references"][0]["references"], ["Widgets"])
            (root / client).write_text("", encoding="utf-8")
            (root / "tools/scripts/core_ui_ownership.json").write_text("{}", encoding="utf-8")
            unreadable = view_removal_readiness(root, prefix)
            self.assertFalse(unreadable["ready"])
            self.assertEqual(unreadable["candidates"], [])

    def test_view_removal_preserves_bridge_and_sees_outside_packet(self):
        prefix = "core/view/include/pulp/view/widgets"
        old = prefix + "/orphan.hpp"
        kept = "core/view/include/pulp/view/editor_bridge_attach.hpp"
        consumer = "core/view/src/consumer.cpp"
        files = {
            **self._removal_files([old, consumer]),
            "tools/scripts/core_ui_ownership.json": json.dumps({"schema_version": 1, "groups": [{
                "id": "attachment", "owner": "stays_in_pulp", "paths": [kept],
                "reason": "Public bridge attachment", "needs_relocation": True,
            }]}),
            "tools/scripts/vellum_d3_units.json": json.dumps({"units": [{"pulp_kept": {"files": [kept]}}]}),
            "core/editor_bridge/include/pulp/view/editor_bridge.hpp": "#pragma once\n",
            "test/client.cpp": "#include <pulp/view/editor_bridge.hpp>\n",
            old: "#pragma once\n", kept: "#pragma once\n", consumer: "",
        }
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, files)

            def check(packet, expected):
                out = StringIO()
                with patch("pulp_ui_deletion_inventory.ROOT", root), patch.object(
                        sys, "argv", ["inventory", "--check-view-removal", packet]), patch.object(
                        sys, "stdout", out):
                    self.assertEqual(main(), expected, out.getvalue())
                return json.loads(out.getvalue())

            self.assertEqual(check(prefix, 0)["candidates"], [old])
            self.assertEqual(check(kept, 1)["protected"], [kept])
            self.assertNotIn(kept, inventory(root)["deletion_paths"]["core/view"])
            self.assertNotIn(kept, check("core/view", 1)["candidates"])
            for bad in ("core/view/missing", "core/view/../editor_bridge", "core/editor_bridge", ""):
                with self.subTest(path=bad):
                    self.assertFalse(check(bad, 1)["ready"])
            for path, source in (
                ("examples/panel/main.cpp", "#include <pulp/view/widgets/orphan.hpp>\n"),
                ("test/widget.cpp", '#include "orphan.hpp"\n'),
                ("test/sibling.cpp", '#include "widgets/orphan.hpp"\n'),
                ("tools/probe.cmake", 'set(inc "${CMAKE_SOURCE_DIR}/' + old + '")\n'),
                (".agents/skills/check/SKILL.md", "Read " + old + ".\n"),
                (consumer, '#include "../include/pulp/view/widgets/orphan.hpp"\n'),
                ("integrations/legacy-platform-hosts/ios/host.mm", "#import <pulp/view/widgets/orphan.hpp>\n"),
            ):
                with self.subTest(path=path):
                    target = root / path
                    target.parent.mkdir(parents=True, exist_ok=True)
                    target.write_text(source, encoding="utf-8")
                    subprocess.run(["git", "add", "--", path], cwd=root, check=True)
                    report = check(prefix, 1)
                    self.assertEqual({row["path"] for row in report["remaining_references"]}, {path})
                    target.write_text("", encoding="utf-8")
                    self.assertTrue(check(prefix, 0)["ready"])

    def test_missing_ledger_is_a_clear_error(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "a.txt").write_text("x", encoding="utf-8")
            subprocess.run(["git", "init", "-q", str(root)], check=True)
            subprocess.run(["git", "add", "--", "a.txt"], cwd=root, check=True)
            with self.assertRaises(SystemExit) as raised:
                inventory(root)
        self.assertIn(LEDGER, str(raised.exception))

    def test_canvas_removal_readiness_rejects_platform_edges_and_unpinned_exports(self):
        def check(extra=None, receipt_files=None, frozen=None):
            with tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                receipt = json.dumps({"files": receipt_files or []})
                files = {
                    LEDGER: "",
                    ".github/vellum-export-receipt/pin.json": json.dumps({
                        "receipt_sha256": hashlib.sha256(receipt.encode()).hexdigest(),
                        "schema_version": 1,
                        "receipt_path": ".github/vellum-export-receipt/receipt.json",
                        "frozen_paths": frozen or [],
                    }),
                    ".github/vellum-export-receipt/receipt.json": receipt,
                }
                files.update(extra or {})
                for name, contents in files.items():
                    path = root / name
                    path.parent.mkdir(parents=True, exist_ok=True)
                    path.write_text(contents, encoding="utf-8")
                subprocess.run(["git", "init", "-q", str(root)], check=True)
                subprocess.run(["git", "add", "--", *files], cwd=root, check=True)
                return canvas_removal_readiness(root)

        self.assertTrue(check()["ready"])

        report = check({
            "core/canvas/include/pulp/canvas/canvas.hpp": "#pragma once\n",
            "integrations/legacy-platform-hosts/win/editor.cpp":
                "#include <pulp/canvas/canvas.hpp>\n",
        })
        self.assertFalse(report["ready"])
        self.assertIn("platform UI edges remain", report["problems"])

        report = check(receipt_files=[{"pulp_path": "core/canvas/src/canvas.cpp"}])
        self.assertFalse(report["ready"])
        self.assertEqual(report["unpinned_export_sources"], ["core/canvas/src/canvas.cpp"])

        report = check(receipt_files=[{"pulp_path": "core/canvas/src/canvas.cpp"},
                                      {"pulp_path": "core/canvas/src/canvas.cpp"}])
        self.assertFalse(report["ready"])
        self.assertIn("duplicate pulp_path", report["unpinned_export_sources"][0])

        report = check(receipt_files=[{"pulp_path": "core/canvas/src/canvas.cpp", "pulp_path": "core/canvas/src/other.cpp"}])
        self.assertFalse(report["ready"])
        self.assertIn("not pinned", report["problems"][0])


if __name__ == "__main__":
    unittest.main()
