"""Static deletion inventory contract."""

import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr
from io import StringIO
from pathlib import Path
from unittest.mock import patch

from pulp_ui_deletion_inventory import LEDGER, OUTPUT, ROOT, inventory, main, render_summary


class DeletionInventoryTest(unittest.TestCase):
    def test_cli_and_checked_in_inventory_are_parseable(self):
        script = ROOT / "tools/scripts/pulp_ui_deletion_inventory.py"
        full = subprocess.check_output([sys.executable, str(script)], cwd=ROOT)
        summary = json.loads((ROOT / OUTPUT).read_text(encoding="utf-8"))
        data = json.loads(full)
        self.assertEqual(summary["full_inventory_sha256"], hashlib.sha256(full).hexdigest())
        self.assertEqual(summary, json.loads(render_summary(data, full)))
        self.assertEqual(data["schema_version"], 1)
        self.assertEqual(set(data["subsystems"]), {
            "core/canvas", "core/render", "core/view", "core/view/js",
            "core/timeline_view", "tools/import-design", "tools/design-ab", "tools/design",
        })
        for owner, entries in data["subsystems"].items():
            with self.subTest(owner=owner):
                self.assertTrue(entries)
                for entry in entries:
                    self.assertTrue((ROOT / entry["path"]).is_file(), entry)

        blockers = data["subsystems"]["core/view"]
        self.assertTrue(any(row["path"] == "inspect/CMakeLists.txt"
                            and row["disposition"] == "blocks_deletion" for row in blockers))
        self.assertTrue(any(row["path"].startswith("integrations/legacy-platform-hosts/win/")
                            and row.get("platforms") == ["windows-x64", "windows-arm64"]
                            and row["disposition"] == "blocks_deletion" for row in blockers))
        self.assertTrue(any(row["path"].startswith("integrations/legacy-platform-hosts/web/")
                            and row["disposition"] == "deleted_with_it" for row in blockers))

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
            (root / OUTPUT).parent.mkdir(parents=True)
            subprocess.run(["git", "init", "-q", str(root)], check=True)
            subprocess.run(["git", "add", "--", *files], cwd=root, check=True)

            def run(mode):
                with patch("pulp_ui_deletion_inventory.ROOT", root), patch.object(
                    sys, "argv", ["pulp_ui_deletion_inventory.py", mode]
                ):
                    return main()

            self.assertEqual(run("--write"), 0)
            self.assertEqual(run("--check"), 0)
            summary = json.loads((root / OUTPUT).read_text(encoding="utf-8"))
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
            with redirect_stderr(StringIO()) as error, self.assertRaises(SystemExit) as raised:
                run("--check")
            self.assertEqual(raised.exception.code, 1)
            self.assertIn("--write", error.getvalue())

            self.assertEqual(run("--write"), 0)
            self.assertEqual(run("--check"), 0)
            refreshed = json.loads((root / OUTPUT).read_text(encoding="utf-8"))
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


if __name__ == "__main__":
    unittest.main()
