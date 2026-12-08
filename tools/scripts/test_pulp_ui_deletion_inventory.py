"""Static deletion inventory contract."""

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from pulp_ui_deletion_inventory import LEDGER, OUTPUT, ROOT, inventory


class DeletionInventoryTest(unittest.TestCase):
    def test_cli_and_checked_in_inventory_are_parseable(self):
        script = ROOT / "tools/scripts/pulp_ui_deletion_inventory.py"
        result = subprocess.run([sys.executable, str(script)], cwd=ROOT,
                                check=True, capture_output=True, encoding="utf-8")
        data = json.loads(result.stdout)
        checked_in = json.loads((ROOT / OUTPUT).read_text(encoding="utf-8"))
        expected = {
            "core/canvas", "core/render", "core/view", "core/view/js",
            "core/timeline_view", "tools/import-design", "tools/design-ab", "tools/design",
        }
        for document in (data, checked_in):
            self.assertEqual(document["schema_version"], 1)
            self.assertEqual(set(document["subsystems"]), expected)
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
