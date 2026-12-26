#!/usr/bin/env python3
"""Regression tests for the SDK public-surface policy."""

from __future__ import annotations

import json
import subprocess
import tempfile
import unittest
from pathlib import Path

import sdk_public_surface_check as policy


class SdkPublicSurfaceCheckTests(unittest.TestCase):
    def tearDown(self) -> None:
        # Fixture repositories are intentionally disposable. Explicit cleanup
        # keeps the source-selftest lane from accumulating worktrees and avoids
        # inheriting a developer's signing or Git maintenance configuration.
        root = getattr(self, "_fixture_root", None)
        if root is not None:
            import shutil
            shutil.rmtree(root, ignore_errors=True)

    def make_repo(self) -> Path:
        root = Path(tempfile.mkdtemp(prefix="pulp-sdk-surface-"))
        self._fixture_root = root
        (root / "docs/policies").mkdir(parents=True)
        (root / "docs/status").mkdir(parents=True)
        (root / "docs/guides").mkdir(parents=True)
        (root / "core/audio/include/pulp/audio").mkdir(parents=True)
        (root / "docs/guides/unified-controls.md").write_text("# controls\n", encoding="utf-8")
        (root / "docs/policies/sdk-public-surface.json").write_text(json.dumps({
            "schema_version": 1,
            "public_header_roots": ["core/*/include/pulp"],
            "inventory": "docs/status/consumption-profiles.json",
            "product_terms": ["private product"],
            "compatibility_terms": {"legacy": ["core/host/include/pulp/host/legacy.hpp"]},
            "inventory_exceptions": [],
            "control_markers": ["control"],
            "control_header_patterns": ["core/audio/include/pulp/audio/*control.hpp"],
            "unified_control_seams": ["HostParamSurface"],
            "unified_control_manifest": "docs/status/sdk-unified-controls.json",
        }), encoding="utf-8")
        (root / "docs/status/sdk-unified-controls.json").write_text(json.dumps({
            "schema_version": 1,
            "controls": [{
                "id": "control-v1",
                "headers": ["pulp/audio/neutral.hpp"],
                "unified_controls": ["HostParamSurface"],
                "consumers": ["consumer"],
                "docs": "guides/unified-controls.md",
            }],
        }), encoding="utf-8")
        (root / "docs/status/consumption-profiles.json").write_text(json.dumps({
            "public_headers_by_root": {
                "core/audio/include": ["pulp/audio/neutral.hpp"]
            }
        }), encoding="utf-8")
        (root / "core/audio/include/pulp/audio/neutral.hpp").write_text("// neutral\n", encoding="utf-8")
        subprocess.run(["git", "init", "-q"], cwd=root, check=True)
        subprocess.run(["git", "config", "user.email", "test@example.invalid"], cwd=root, check=True)
        subprocess.run(["git", "config", "user.name", "SDK test"], cwd=root, check=True)
        subprocess.run(["git", "add", "."], cwd=root, check=True)
        subprocess.run(["git", "commit", "-qm", "fixture"], cwd=root, check=True)
        return root

    def test_clean_source_passes(self) -> None:
        root = self.make_repo()
        self.assertEqual(policy.check(root, None, None), [])

    def test_new_product_term_fails(self) -> None:
        root = self.make_repo()
        header = root / "core/audio/include/pulp/audio/new.hpp"
        header.write_text("// private product\n", encoding="utf-8")
        subprocess.run(["git", "add", "."], cwd=root, check=True)
        subprocess.run(["git", "commit", "-qm", "bad public header"], cwd=root, check=True)
        errors = policy.check(root, "HEAD~1", None)
        self.assertTrue(any("product term" in error for error in errors))

    def test_control_header_requires_manifest_row(self) -> None:
        root = self.make_repo()
        header = root / "core/audio/include/pulp/audio/missing_control.hpp"
        header.write_text("// control contract\n", encoding="utf-8")
        subprocess.run(["git", "add", "."], cwd=root, check=True)
        subprocess.run(["git", "commit", "-qm", "bad control header"], cwd=root, check=True)
        errors = policy.check(root, "HEAD~1", None)
        self.assertTrue(any("unified-controls row" in error for error in errors))


if __name__ == "__main__":
    unittest.main(verbosity=1)
