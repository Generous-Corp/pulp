#!/usr/bin/env python3
"""The real tree has one owner per file, and each way of losing that fails."""

from __future__ import annotations
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
from core_ui_ownership import (D3_PATH, DATA_PATH, PIN_PATH, ROOT, OwnershipError,  # noqa: E402
                               ownership, tracked_files)
EXPORTED = "core/view/src/view.cpp"
KEPT = "core/view/src/bridge.cpp"
MAC = "core/view/platform/mac/host.mm"
SUCCESSOR = "integrations/pulp-vellum-components/src/panel.cpp"
def groups():
    return [
        {"id": "kept", "owner": "stays_in_pulp", "reason": "r", "paths": [KEPT],
         "successors": {KEPT: SUCCESSOR}},
        {"id": "mac", "owner": "deleted_with", "reason": "r", "platforms": ["macos"], "paths": [MAC]},
    ]
class Fixture(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        self.write(PIN_PATH, json.dumps({"schema_version": 1, "receipt_path": ".github/vellum-export-receipt/receipt.json", "frozen_paths": []}))
        self.write(".github/vellum-export-receipt/receipt.json", json.dumps({"files": [{"pulp_path": EXPORTED}]}))
        self.write(D3_PATH, json.dumps({"units": [{"pulp_kept": {"files": []}}]}))
        for path in (EXPORTED, KEPT, MAC, SUCCESSOR):
            self.write(path, "\n")
        self.data(groups())
    def write(self, path, text):
        (self.root / path).parent.mkdir(parents=True, exist_ok=True)
        (self.root / path).write_text(text, encoding="utf-8")
        subprocess.run(["git", "add", "--", path], cwd=self.root, check=True)
    def data(self, value):
        self.write(DATA_PATH, json.dumps({"schema_version": 1, "groups": value}))
    def assertProblem(self, text):
        problems = ownership(self.root)[1]
        self.assertTrue(any(text in problem for problem in problems), problems)
    def test_clean_fixture_assigns_every_file(self):
        rows, problems = ownership(self.root)
        self.assertEqual([], problems)
        self.assertEqual({EXPORTED: "moves_to_vellum", KEPT: "stays_in_pulp", MAC: "deleted_with"},
                         {path: row["owner"] for path, row in rows.items()})
    def test_new_file_without_an_owner_fails(self):
        for path in ("core/view/src/new.cpp", "core/canvas/src/new.cpp", "core/render/src/new.cpp"):
            self.write(path, "\n")
            self.assertProblem(f"no owner: {path}")
    def test_file_in_two_groups_fails(self):
        value = groups()
        value[1]["paths"].append(KEPT)
        self.data(value)
        self.assertProblem(f"listed twice: {KEPT}")
    def test_file_twice_in_one_group_fails(self):
        value = groups()
        value[1]["paths"].append(MAC)
        self.data(value)
        self.assertProblem(f"listed twice: {MAC}")
    def test_exported_file_listed_again_fails(self):
        value = groups()
        value[1]["paths"].append(EXPORTED)
        self.data(value)
        self.assertProblem(f"listed twice: {EXPORTED} (export receipt")
    def test_exported_override(self):
        value = groups() + [{"id": "override", "owner": "stays_in_pulp", "reason": "r",
                             "exported": True, "paths": [EXPORTED]}]
        self.data(value)
        self.assertEqual([], ownership(self.root)[1])
        self.write(".github/vellum-export-receipt/receipt.json", json.dumps({"files": []}))
        self.assertProblem("is \"exported\": true but the receipt does not list")
    def test_row_for_a_deleted_file_fails(self):
        subprocess.run(["git", "rm", "-q", "-f", MAC], cwd=self.root, check=True)
        self.assertProblem("stale row")
    def test_repeated_json_key_fails(self):
        self.write(DATA_PATH, '{"schema_version": 1, "groups": [], "groups": []}')
        with self.assertRaisesRegex(OwnershipError, "repeated JSON key"):
            ownership(self.root)
    def test_missing_receipt_fails(self):
        (self.root / ".github/vellum-export-receipt/receipt.json").unlink()
        with self.assertRaises(OwnershipError):
            ownership(self.root)
    def test_bad_owner_platform_and_successor_fail(self):
        for index, key, bad, expected in (
                (0, "owner", "undecided", "unknown owner"),
                (1, "platforms", ["beos"], "platforms must be"),
                (1, "platforms", ["all", "macos"], "platforms must be"),
                (1, "platforms", [], "platforms must be"),
                (0, "successors", {KEPT: "integrations/gone.cpp"}, "successor of")):
            value = groups()
            value[index][key] = bad
            self.data(value)
            self.assertProblem(expected)
    def test_successor_outside_declared_roots_fails(self):
        path = "integrations/unrelated/panel.cpp"
        self.write(path, "\n")
        value = groups()
        value[0]["successors"] = {KEPT: path}
        self.data(value)
        self.assertProblem("outside the declared successor directories")
    def test_vellum_group_names_a_counterpart_or_a_gap(self):
        value = groups()
        value[1] = {"id": "moved", "owner": "moves_to_vellum", "reason": "r", "paths": [MAC]}
        self.data(value)
        self.assertProblem("needs vellum_paths")
    def test_kept_code_cannot_move_and_2d_renderer_cannot_stay(self):
        self.write(D3_PATH, json.dumps({"units": [{"pulp_kept": {"files": [KEPT]}}]}))
        value = groups()
        value[0] = {"id": "moved", "owner": "moves_to_vellum", "reason": "r", "paths": [KEPT],
                    "vellum_gap": True}
        self.data(value)
        self.assertProblem("is pulp_kept")
        surface = "core/render/src/skia_surface.cpp"
        self.write(surface, "\n")
        value = groups()
        value.append({"id": "renderer", "owner": "stays_in_pulp", "reason": "r", "paths": [surface]})
        self.data(value)
        self.assertProblem(f"{surface} is 2D renderer source")
    def test_kept_code_rejects_deleted_owner(self):
        self.write(D3_PATH, json.dumps({"units": [{"pulp_kept": {"files": [KEPT]}}]}))
        value = groups()
        value[0] = {"id": "deleted", "owner": "deleted_with", "reason": "r",
                    "platforms": ["macos"], "paths": [KEPT]}
        self.data(value)
        self.assertProblem(f"{KEPT} is pulp_kept")
    def test_malformed_receipt_and_pin_path_fail_closed(self):
        self.write(".github/vellum-export-receipt/receipt.json", json.dumps({"files": [EXPORTED, EXPORTED]}))
        with self.assertRaisesRegex(OwnershipError, "receipt"):
            ownership(self.root)
        self.write(PIN_PATH, json.dumps({"schema_version": 1, "receipt_path": "../outside.json", "frozen_paths": []}))
        with self.assertRaisesRegex(OwnershipError, "receipt_path"):
            ownership(self.root)
    def test_symlinked_receipt_is_rejected_before_resolution(self):
        target = self.root / "real-receipt.json"
        target.write_text(json.dumps({"files": [{"pulp_path": EXPORTED}]}), encoding="utf-8")
        subprocess.run(["git", "add", "--", str(target.relative_to(self.root))], cwd=self.root, check=True)
        receipt = self.root / ".github/vellum-export-receipt/receipt.json"
        receipt.unlink()
        receipt.symlink_to(target)
        subprocess.run(["git", "add", "--", str(receipt.relative_to(self.root))], cwd=self.root, check=True)
        with self.assertRaisesRegex(OwnershipError, "symlink"):
            ownership(self.root)
    def test_malformed_group_is_reported_without_indexing(self):
        value = groups()
        value[0]["paths"] = "not-a-list"
        value[0]["needs_relocation"] = "yes"
        self.data(value)
        problems = ownership(self.root)[1]
        self.assertTrue(any("paths must be" in problem for problem in problems), problems)
        self.assertTrue(any("needs_relocation must be a boolean" in problem for problem in problems), problems)
    def test_duplicate_receipt_key_fails_closed(self):
        self.write(".github/vellum-export-receipt/receipt.json",
                   '{"files":[{"pulp_path":"%s","pulp_path":"%s"}]}' % (EXPORTED, EXPORTED))
        with self.assertRaisesRegex(OwnershipError, "repeated JSON key"):
            ownership(self.root)
    def test_manifest_and_d3_symlinks_are_rejected(self):
        for path in (DATA_PATH, D3_PATH):
            target = self.root / (path + ".real")
            target.write_text((self.root / path).read_text(), encoding="utf-8")
            subprocess.run(["git", "add", "--", str(target.relative_to(self.root))], cwd=self.root, check=True)
            original = self.root / path
            original.unlink()
            original.symlink_to(target)
            subprocess.run(["git", "add", "--", str(original.relative_to(self.root))], cwd=self.root, check=True)
            with self.assertRaisesRegex(OwnershipError, "symlink"):
                ownership(self.root)
            original.unlink()
            original.write_text(target.read_text(), encoding="utf-8")
            subprocess.run(["git", "add", "--", str(original.relative_to(self.root))], cwd=self.root, check=True)
    def test_malformed_d3_files_fail_closed(self):
        self.write(D3_PATH, json.dumps({"units": [{"pulp_kept": {"files": "scalar"}}]}))
        with self.assertRaisesRegex(OwnershipError, "files must be an array"):
            ownership(self.root)
class Checkout(unittest.TestCase):
    def test_every_file_has_exactly_one_owner(self):
        rows, problems = ownership(ROOT)
        self.assertEqual([], problems)
        self.assertEqual(tracked_files(ROOT), set(rows))
if __name__ == "__main__":
    unittest.main()
