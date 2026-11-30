#!/usr/bin/env python3
"""pulp-import-design copies a local asset from outside the design only on request.

A design names its assets by path, so a crafted one could name any file on
the host (`../external/art.png`, `../../.ssh/id_rsa`) and have the importer
copy it into the saved document's `assets/`. The importer copies a local
asset only from inside the design's own directory (or the host's asset
cache) unless the user allows another folder with `--asset-root <dir>`.
Otherwise such an import fails with an error naming the file and the fix,
and writes no asset.

The cases, end to end through the CLI:
  - a design naming a file outside its directory fails, names the file, and
    copies nothing, even when that file exists;
  - with `--asset-root` naming that folder (relative to the working
    directory), the file is copied into `<output>/assets/<sha256>.png`, and
    the saved document still paints it after the source is deleted;
  - a symlink inside an allowed folder that points outside it is refused;
  - a missing external file is refused the same way, before any lookup, so
    the answer reveals nothing about which outside files exist;
  - a dry run is refused too, and prints neither the path nor the file's hash.

Usage: test_import_design_external_asset.py --importer <pulp-import-design>
                                            --observer <pulp-design-ir-observe>
"""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

IMAGE = Path(__file__).resolve().parent / "fixtures/import-fidelity/assets/knob_ref.png"
IMPORTER: Path | None = None
OBSERVER: Path | None = None

DESIGN = {
    "type": "frame", "name": "Screen",
    "style": {"width": 120, "height": 120, "backgroundColor": "#202428"},
    "children": [{"type": "image", "name": "Art", "style": {"width": 60, "height": 100},
                  "attributes": {"src": "../external/art.png"}}],
}


class ExternalAssetTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        (self.root / "src").mkdir()
        (self.root / "external").mkdir()
        (self.root / "src" / "design.json").write_text(json.dumps(DESIGN), encoding="utf-8")
        self.output = self.root / "out" / "design.ir.json"

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def import_design(self, *extra: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(IMPORTER), "--from", "stitch", "--file", str(self.root / "src" / "design.json"),
             "--emit", "ir-json", "--output", str(self.output), *extra],
            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120,
            cwd=self.root / "src")

    def render(self, name: str) -> bytes:
        png = self.root / f"{name}.png"
        result = subprocess.run(
            [str(OBSERVER), "--input", str(self.output), "--render", str(png),
             "--layout", str(self.root / f"{name}.json"), "--width", "120", "--height", "120"],
            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr[-400:])
        self.assertNotIn("refused", result.stderr)
        return png.read_bytes()

    def manifest_asset(self) -> dict:
        assets = json.loads(self.output.read_text(encoding="utf-8"))["assetManifest"]["assets"]
        self.assertEqual(len(assets), 1, assets)
        return assets[0]

    def test_external_asset_is_refused_and_not_copied(self) -> None:
        source = self.root / "external" / "art.png"
        shutil.copy2(IMAGE, source)

        result = self.import_design()
        self.assertNotEqual(result.returncode, 0, result.stdout[-400:])
        self.assertIn("outside the design directory", result.stderr)
        self.assertIn("copy the asset into the design's folder", result.stderr)
        self.assertIn("--asset-root", result.stderr)
        self.assertIn(str(source.name), result.stderr)
        self.assertFalse((self.output.parent / "assets").exists(),
                         "nothing from outside the design may be copied")
        self.assertFalse(self.output.exists(), "a refused import must not save a document")

    def test_asset_root_admits_the_external_folder(self) -> None:
        source = self.root / "external" / "art.png"
        shutil.copy2(IMAGE, source)
        expected_hash = hashlib.sha256(source.read_bytes()).hexdigest()

        result = self.import_design("--asset-root", "../external")
        self.assertEqual(result.returncode, 0, result.stderr[-400:])
        asset = self.manifest_asset()
        self.assertEqual(asset["local_path"], f"assets/{expected_hash}.png")
        copied = self.output.parent / asset["local_path"]
        self.assertEqual(hashlib.sha256(copied.read_bytes()).hexdigest(), expected_hash)

        # The saved document paints the copy with the source gone.
        shutil.rmtree(self.root / "external")
        painted = self.render("painted")
        shutil.rmtree(self.output.parent / "assets")
        self.assertNotEqual(painted, self.render("absent"))

    def test_asset_root_does_not_admit_a_symlink_pointing_out(self) -> None:
        secret = self.root / "secret.png"
        shutil.copy2(IMAGE, secret)
        (self.root / "external" / "art.png").symlink_to(secret)

        result = self.import_design("--asset-root", "../external")
        self.assertNotEqual(result.returncode, 0, result.stdout[-400:])
        self.assertIn("outside the design directory", result.stderr)
        self.assertFalse((self.output.parent / "assets").exists())

    def test_asset_root_must_be_a_directory(self) -> None:
        result = self.import_design("--asset-root", "../missing")
        self.assertEqual(result.returncode, 2, result.stderr[-400:])
        self.assertIn("--asset-root requires an existing directory", result.stderr)

    def test_missing_external_file_is_refused_the_same_way(self) -> None:
        # Refused before any lookup, so the answer does not reveal whether an
        # outside file exists.
        result = self.import_design()
        self.assertNotEqual(result.returncode, 0, result.stdout[-400:])
        self.assertIn("outside the design directory", result.stderr)
        self.assertNotIn("asset-unresolved", result.stderr)
        self.assertFalse(self.output.exists())

    def test_dry_run_refuses_without_reading_the_file(self) -> None:
        source = self.root / "external" / "art.png"
        shutil.copy2(IMAGE, source)
        digest = hashlib.sha256(source.read_bytes()).hexdigest()
        result = self.import_design("--dry-run")
        self.assertNotEqual(result.returncode, 0, result.stdout[-400:])
        self.assertIn("outside the design directory", result.stderr)
        self.assertNotIn(digest, result.stdout + result.stderr)
        self.assertNotIn(str(source), result.stdout)


def main() -> int:
    global IMPORTER, OBSERVER
    parser = argparse.ArgumentParser()
    parser.add_argument("--importer", required=True, type=Path)
    parser.add_argument("--observer", required=True, type=Path)
    args, rest = parser.parse_known_args()
    IMPORTER, OBSERVER = args.importer.resolve(), args.observer.resolve()
    return 0 if unittest.main(argv=[sys.argv[0], *rest], exit=False).result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.exit(main())
