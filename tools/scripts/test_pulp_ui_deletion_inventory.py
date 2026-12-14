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

from pulp_ui_deletion_inventory import LEDGER, ROOT, inventory, main, render_json, render_summary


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
    def test_cli_inventory_and_summary_agree(self):
        script = ROOT / "tools/scripts/pulp_ui_deletion_inventory.py"
        full = subprocess.check_output([sys.executable, str(script)], cwd=ROOT)
        summary_bytes = subprocess.check_output([sys.executable, str(script), "--summary"], cwd=ROOT)
        summary = json.loads(summary_bytes)
        data = json.loads(full)
        self.assertEqual(summary["full_inventory_sha256"], hashlib.sha256(full).hexdigest())
        self.assertEqual(summary_bytes.decode("utf-8"), render_summary(data, full))
        self.assertEqual(summary["generate_summary"],
                         "python3 tools/scripts/pulp_ui_deletion_inventory.py --summary")
        self.assertEqual(data["schema_version"], 1)
        self.assertEqual(set(data["subsystems"]), {
            "core/canvas", "core/render", "core/view", "core/view/js",
            "core/timeline_view", "tools/import-design", "tools/design-ab", "tools/design",
        })
        for owner, entries in data["subsystems"].items():
            with self.subTest(owner=owner):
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
        self.assertEqual(by_path["inspect/CMakeLists.txt"]["disposition"], "blocks_deletion")
        self.assertEqual(by_path["integrations/legacy-platform-hosts/win/editor.cpp"]["platforms"],
                         ["windows-x64", "windows-arm64"])
        self.assertEqual(by_path["integrations/legacy-platform-hosts/win/editor.cpp"]["disposition"],
                         "blocks_deletion")
        self.assertEqual(by_path["integrations/legacy-platform-hosts/web/src/ui.cpp"]["disposition"],
                         "deleted_with_it")
        # Retained code in the same subsystem still depends on the candidate (f1).
        self.assertEqual(by_path["core/view/src/script_inspector_bridge.cpp"]["disposition"],
                         "blocks_deletion")

    def test_retained_renderer_include_of_2d_candidate_is_reported(self):
        with tempfile.TemporaryDirectory() as directory:
            root = self._repo(directory, {
                "core/render/include/pulp/render/skia_surface.hpp": "#pragma once\n",
                "core/render/src/gpu_pass.cpp": "#include <pulp/render/skia_surface.hpp>\n",
                "core/render/src/render_loop.cpp": "#include <pulp/render/skia_surface.hpp>\n",
            })
            rows = inventory(root)["subsystems"]["core/render"]
        includes = {row["path"]: row for row in rows if row["kind"] == "include"}
        self.assertEqual(set(includes), {"core/render/src/gpu_pass.cpp"})
        self.assertEqual(includes["core/render/src/gpu_pass.cpp"]["disposition"], "blocks_deletion")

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

    def test_missing_ledger_is_a_clear_error(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "a.txt").write_text("x", encoding="utf-8")
            subprocess.run(["git", "init", "-q", str(root)], check=True)
            subprocess.run(["git", "add", "--", "a.txt"], cwd=root, check=True)
            with self.assertRaises(SystemExit) as raised:
                inventory(root)
        self.assertIn(LEDGER, str(raised.exception))


if __name__ == "__main__":
    unittest.main()
