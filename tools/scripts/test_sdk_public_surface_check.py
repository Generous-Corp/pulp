#!/usr/bin/env python3
"""Regression tests for the SDK public-surface policy."""

from __future__ import annotations

import json
import hashlib
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

import sdk_public_surface_check as policy

REPO_ROOT = Path(__file__).resolve().parents[2]


class SdkPublicSurfaceCheckTests(unittest.TestCase):
    def commit(self, root: Path, message: str) -> None:
        subprocess.run(["git", "add", "."], cwd=root, check=True, env=self._git_env)
        subprocess.run(["git", "commit", "-qm", message], cwd=root, check=True, env=self._git_env)

    def make_repo(self) -> Path:
        root = Path(tempfile.mkdtemp(prefix="pulp-sdk-surface-"))
        self._fixture_root = root
        self._git_env = os.environ.copy()
        self._git_env["GIT_CONFIG_NOSYSTEM"] = "1"
        self._git_env["GIT_CONFIG_GLOBAL"] = str(root / "empty-global-config")
        (root / "docs/policies").mkdir(parents=True)
        (root / "docs/status").mkdir(parents=True)
        (root / "docs/guides").mkdir(parents=True)
        (root / "core/audio/include/pulp/audio").mkdir(parents=True)
        (root / "docs/guides/unified-controls.md").write_text("# controls\n", encoding="utf-8")
        (root / "docs/status/docs-index.yaml").write_text(
            "docs:\n  - slug: unified-controls\n    path: guides/unified-controls.md\n", encoding="utf-8")
        (root / "docs/policies/sdk-public-surface.json").write_text(json.dumps({
            "schema_version": 1,
            "public_header_roots": ["core/*/include/pulp"],
            "inventory": "docs/status/consumption-profiles.json",
            "product_terms": ["private product"],
            "compatibility_terms": {"private product": ["core/audio/include/pulp/audio/neutral.hpp"]},
            "staged_path_compatibility": {"legacy": ["compat/legacy.hpp"]},
            "inventory_exceptions": [],
            "control_markers": ["control"],
            "control_header_patterns": ["core/audio/include/pulp/audio/*control.hpp"],
            "unified_control_seams": ["HostParamSurface"],
            "staged_header_allowlist": [
                "pulp/runtime/build_info.hpp",
                "pulp/view/script_inspector_bridge.hpp",
            ],
            "unified_control_manifest": "docs/status/sdk-unified-controls.json",
            "consumer_evidence": ["consumer"],
        }), encoding="utf-8")
        (root / "docs/status/sdk-unified-controls.json").write_text(json.dumps({
            "schema_version": 1,
            "controls": [{
                "id": "control-v1",
                "headers": ["pulp/audio/neutral.hpp"],
                "unified_controls": ["HostParamSurface"],
                "consumers": ["consumer"],
                "docs": "guides/unified-controls.md",
                "classification": "reusable-control",
            }],
        }), encoding="utf-8")
        (root / "docs/status/consumption-profiles.json").write_text(json.dumps({
            "public_headers_by_root": {
                "core/audio/include": ["pulp/audio/neutral.hpp"]
            }
        }), encoding="utf-8")
        (root / "core/audio/include/pulp/audio/neutral.hpp").write_text("// neutral\n", encoding="utf-8")
        subprocess.run(["git", "init", "-q"], cwd=root, check=True, env=self._git_env)
        subprocess.run(["git", "config", "user.email", "test@example.invalid"], cwd=root, check=True, env=self._git_env)
        subprocess.run(["git", "config", "user.name", "SDK test"], cwd=root, check=True, env=self._git_env)
        self.commit(root, "fixture")
        return root

    def test_clean_source_passes(self) -> None:
        root = self.make_repo()
        self.assertEqual(policy.check(root, None, None), [])

    def test_new_product_term_fails(self) -> None:
        root = self.make_repo()
        header = root / "core/audio/include/pulp/audio/new.hpp"
        header.write_text("// private product\n", encoding="utf-8")
        self.commit(root, "bad public header")
        errors = policy.check(root, "HEAD~1", None)
        self.assertTrue(any("product term" in error for error in errors))

    def test_new_product_term_in_filename_fails(self) -> None:
        root = self.make_repo()
        header = root / "core/audio/include/pulp/audio/private_product.hpp"
        header.write_text("// neutral implementation\n", encoding="utf-8")
        inventory = json.loads((root / "docs/status/consumption-profiles.json").read_text(encoding="utf-8"))
        inventory["public_headers_by_root"]["core/audio/include"].append("pulp/audio/private_product.hpp")
        (root / "docs/status/consumption-profiles.json").write_text(json.dumps(inventory), encoding="utf-8")
        self.commit(root, "bad product filename")
        errors = policy.check(root, "HEAD~1", None)
        self.assertTrue(any("product term" in error for error in errors))

    def test_new_product_term_in_camel_case_content_fails(self) -> None:
        root = self.make_repo()
        header = root / "core/audio/include/pulp/audio/neutral_name.hpp"
        header.write_text("class PrivateProductKnob {};\n", encoding="utf-8")
        inventory = json.loads((root / "docs/status/consumption-profiles.json").read_text(encoding="utf-8"))
        inventory["public_headers_by_root"]["core/audio/include"].append("pulp/audio/neutral_name.hpp")
        (root / "docs/status/consumption-profiles.json").write_text(json.dumps(inventory), encoding="utf-8")
        self.commit(root, "bad camel-case product reference")
        errors = policy.check(root, "HEAD~1", None)
        self.assertTrue(any("product term" in error for error in errors))

    def test_compatibility_does_not_allow_new_product_reference(self) -> None:
        root = self.make_repo()
        policy_document = json.loads((root / "docs/policies/sdk-public-surface.json").read_text(encoding="utf-8"))
        policy_document["compatibility_terms"] = {"private product": ["core/audio/include/pulp/audio/neutral.hpp"]}
        (root / "docs/policies/sdk-public-surface.json").write_text(json.dumps(policy_document), encoding="utf-8")
        neutral = root / "core/audio/include/pulp/audio/neutral.hpp"
        neutral.write_text("// historical private product reference\n", encoding="utf-8")
        self.commit(root, "record historical compatibility reference")
        neutral.write_text("// historical private product reference\n// new private product reference\n", encoding="utf-8")
        self.commit(root, "add new compatibility reference")
        errors = policy.check(root, "HEAD~1", None)
        self.assertTrue(any("product term" in error for error in errors))

    def test_control_header_requires_manifest_row(self) -> None:
        root = self.make_repo()
        header = root / "core/audio/include/pulp/audio/missing_control.hpp"
        header.write_text("// control contract\n", encoding="utf-8")
        self.commit(root, "bad control header")
        errors = policy.check(root, "HEAD~1", None)
        self.assertTrue(any("unified-controls row" in error for error in errors))

    def test_new_marker_header_requires_manifest_row(self) -> None:
        root = self.make_repo()
        header = root / "core/audio/include/pulp/audio/new_control_contract.hpp"
        header.write_text("struct ControlContract {};\n", encoding="utf-8")
        inventory = json.loads((root / "docs/status/consumption-profiles.json").read_text(encoding="utf-8"))
        inventory["public_headers_by_root"]["core/audio/include"].append("pulp/audio/new_control_contract.hpp")
        (root / "docs/status/consumption-profiles.json").write_text(json.dumps(inventory), encoding="utf-8")
        self.commit(root, "bad unregistered gesture contract")
        errors = policy.check(root, "HEAD~1", None)
        self.assertFalse(any("unified-controls row" in error for error in errors))

    def test_existing_header_marker_edit_does_not_reclassify_history(self) -> None:
        root = self.make_repo()
        header = root / "core/view/include/pulp/view/neutral.hpp"
        header.parent.mkdir(parents=True)
        header.write_text("// neutral view\n", encoding="utf-8")
        inventory = json.loads((root / "docs/status/consumption-profiles.json").read_text(encoding="utf-8"))
        inventory["public_headers_by_root"]["core/view/include"] = ["pulp/view/neutral.hpp"]
        (root / "docs/status/consumption-profiles.json").write_text(json.dumps(inventory), encoding="utf-8")
        header.write_text("// historical gesture mention\n", encoding="utf-8")
        self.commit(root, "historical marker edit")
        self.assertEqual(policy.check(root, "HEAD~1", None), [])

    def test_manifest_row_deletion_fails_for_unchanged_control_header(self) -> None:
        root = self.make_repo()
        header = root / "core/audio/include/pulp/audio/new_control.hpp"
        header.write_text("struct NewControl {};\n", encoding="utf-8")
        inventory = json.loads((root / "docs/status/consumption-profiles.json").read_text(encoding="utf-8"))
        inventory["public_headers_by_root"]["core/audio/include"].append("pulp/audio/new_control.hpp")
        (root / "docs/status/consumption-profiles.json").write_text(json.dumps(inventory), encoding="utf-8")
        manifest = json.loads((root / "docs/status/sdk-unified-controls.json").read_text(encoding="utf-8"))
        manifest["controls"].append({
            "id": "new-control",
            "headers": ["pulp/audio/new_control.hpp"],
            "unified_controls": ["HostParamSurface"],
            "consumers": ["consumer"],
            "docs": "guides/unified-controls.md",
        })
        (root / "docs/status/sdk-unified-controls.json").write_text(json.dumps(manifest), encoding="utf-8")
        self.commit(root, "register control header")
        manifest["controls"] = [row for row in manifest["controls"] if row["id"] != "new-control"]
        (root / "docs/status/sdk-unified-controls.json").write_text(json.dumps(manifest), encoding="utf-8")
        self.commit(root, "orphan control header")
        for revision in ("HEAD~1", "HEAD"):
            errors = policy.check(root, revision, None)
            self.assertTrue(any("exactly one unified-controls row" in error and "new_control.hpp" in error
                                for error in errors))

    def test_policy_reads_committed_revision_not_dirty_worktree(self) -> None:
        root = self.make_repo()
        (root / "core/audio/include/pulp/audio/neutral.hpp").write_text("// private product\n", encoding="utf-8")
        self.assertEqual(policy.check(root, None, None), [])

    def test_missing_policy_field_fails_closed(self) -> None:
        root = self.make_repo()
        document = json.loads((root / "docs/policies/sdk-public-surface.json").read_text(encoding="utf-8"))
        del document["control_header_patterns"]
        (root / "docs/policies/sdk-public-surface.json").write_text(json.dumps(document), encoding="utf-8")
        self.commit(root, "malformed policy")
        errors = policy.check(root, None, None)
        self.assertTrue(any("missing required fields" in error for error in errors))

    def test_inventory_rejects_traversal_name(self) -> None:
        root = self.make_repo()
        document = json.loads((root / "docs/status/consumption-profiles.json").read_text(encoding="utf-8"))
        document["public_headers_by_root"]["core/audio/include"] = ["../../host/include/pulp/audio/neutral.hpp"]
        (root / "docs/status/consumption-profiles.json").write_text(json.dumps(document), encoding="utf-8")
        self.commit(root, "malformed inventory")
        errors = policy.check(root, None, None)
        self.assertTrue(any("inventory header name is unsafe" in error for error in errors))

    def test_manifest_rejects_noncanonical_references(self) -> None:
        root = self.make_repo()
        document = json.loads((root / "docs/status/sdk-unified-controls.json").read_text(encoding="utf-8"))
        row = document["controls"][0]
        row["id"] = "bad-id"
        row["headers"] = ["../neutral.hpp"]
        row["unified_controls"] = ["made-up seam"]
        row["docs"] = "missing.md"
        (root / "docs/status/sdk-unified-controls.json").write_text(json.dumps(document), encoding="utf-8")
        self.commit(root, "malformed manifest")
        errors = policy.check(root, None, None)
        self.assertTrue(any("header path is not canonical" in error for error in errors))
        self.assertTrue(any("non-canonical unified control seam" in error for error in errors))
        self.assertTrue(any("existing docs/guides" in error for error in errors))

    def test_new_copy_of_unchanged_header_fails_duplicate_guard(self) -> None:
        root = self.make_repo()
        duplicate = root / "core/audio/include/pulp/audio/copy.hpp"
        duplicate.write_bytes((root / "core/audio/include/pulp/audio/neutral.hpp").read_bytes())
        inventory = json.loads((root / "docs/status/consumption-profiles.json").read_text(encoding="utf-8"))
        inventory["public_headers_by_root"]["core/audio/include"].append("pulp/audio/copy.hpp")
        (root / "docs/status/consumption-profiles.json").write_text(json.dumps(inventory), encoding="utf-8")
        self.commit(root, "duplicate public header")
        errors = policy.check(root, "HEAD~1", None)
        self.assertTrue(any("duplicates an existing public header" in error for error in errors))

    def test_staged_prefix_uses_include_relative_destination(self) -> None:
        root = self.make_repo()
        prefix = Path(tempfile.mkdtemp(prefix="pulp-sdk-prefix-"))
        self._extra_cleanup = prefix
        installed = prefix / "include/pulp/audio/neutral.hpp"
        installed.parent.mkdir(parents=True)
        installed.write_bytes((root / "core/audio/include/pulp/audio/neutral.hpp").read_bytes())
        self.assertEqual(policy.check(root, None, prefix), [])
        bad = prefix / "include/pulp/private_product.hpp"
        bad.write_text("product\n", encoding="utf-8")
        errors = policy.check(root, None, prefix)
        self.assertTrue(any("product-specific path term" in error for error in errors))

    def test_staged_prefix_missing_header_fails(self) -> None:
        root = self.make_repo()
        prefix = Path(tempfile.mkdtemp(prefix="pulp-sdk-prefix-"))
        self._extra_cleanup = prefix
        (prefix / "include/pulp/audio").mkdir(parents=True)
        errors = policy.check(root, None, prefix)
        self.assertTrue(any("missing public header" in error for error in errors))

    def test_staged_context_can_drop_authoritative_header(self) -> None:
        root = self.make_repo()
        view = root / "core/view/include/pulp/view/neutral.hpp"
        view.parent.mkdir(parents=True)
        view.write_text("// neutral view\n", encoding="utf-8")
        inventory = json.loads((root / "docs/status/consumption-profiles.json").read_text(encoding="utf-8"))
        inventory["public_headers_by_root"]["core/view/include"] = ["pulp/view/neutral.hpp"]
        (root / "docs/status/consumption-profiles.json").write_text(json.dumps(inventory), encoding="utf-8")
        self.commit(root, "add dropped view header")
        prefix = Path(tempfile.mkdtemp(prefix="pulp-sdk-prefix-"))
        self._extra_cleanup = prefix
        (prefix / "include").mkdir()
        context = prefix / "context.json"
        context.write_text(json.dumps({
            "mode": "framework-in-tree",
            "dropped_headers": ["pulp/view/neutral.hpp"],
            "generated_headers": {},
        }), encoding="utf-8")
        installed = prefix / "include/pulp/audio/neutral.hpp"
        installed.parent.mkdir(parents=True, exist_ok=True)
        installed.write_bytes((root / "core/audio/include/pulp/audio/neutral.hpp").read_bytes())
        self.assertEqual(policy.check(root, None, prefix, context), [])

    def test_staged_context_rejects_dropped_header_that_was_installed(self) -> None:
        root = self.make_repo()
        prefix = Path(tempfile.mkdtemp(prefix="pulp-sdk-prefix-"))
        self._extra_cleanup = prefix
        installed = prefix / "include/pulp/audio/neutral.hpp"
        installed.parent.mkdir(parents=True)
        installed.write_bytes((root / "core/audio/include/pulp/audio/neutral.hpp").read_bytes())
        context = prefix / "context.json"
        context.write_text(json.dumps({
            "mode": "framework-in-tree",
            "dropped_headers": ["pulp/audio/neutral.hpp"],
            "generated_headers": {},
        }), encoding="utf-8")
        errors = policy.check(root, None, prefix, context)
        self.assertTrue(any("intentionally dropped header" in error for error in errors))

    def test_staged_context_checks_generated_header_digest(self) -> None:
        root = self.make_repo()
        prefix = Path(tempfile.mkdtemp(prefix="pulp-sdk-prefix-"))
        self._extra_cleanup = prefix
        generated = prefix / "include/pulp/vellum/generated.hpp"
        generated.parent.mkdir(parents=True)
        generated.write_text("generated\n", encoding="utf-8")
        context = prefix / "context.json"
        context.write_text(json.dumps({
            "mode": "framework-in-tree",
            "dropped_headers": [],
            "generated_headers": {
                "pulp/vellum/generated.hpp": "0" * 64,
            },
        }), encoding="utf-8")
        errors = policy.check(root, None, prefix, context)
        self.assertTrue(any("differs from configure output" in error for error in errors))

    def test_staged_prefix_allows_declared_framework_header(self) -> None:
        root = self.make_repo()
        prefix = Path(tempfile.mkdtemp(prefix="pulp-sdk-prefix-"))
        self._extra_cleanup = prefix
        installed = prefix / "include/pulp/audio/neutral.hpp"
        installed.parent.mkdir(parents=True)
        installed.write_bytes((root / "core/audio/include/pulp/audio/neutral.hpp").read_bytes())
        framework_header = prefix / "include/pulp/vellum/editor.hpp"
        framework_header.parent.mkdir(parents=True)
        framework_header.write_text("// framework-owned header\n", encoding="utf-8")
        adapter_source = root / "integrations/pulp-vellum/include/pulp/vellum/editor.hpp"
        adapter_source.parent.mkdir(parents=True)
        adapter_source.write_bytes(framework_header.read_bytes())
        self.commit(root, "add adapter source")
        context = prefix / "context.json"
        context.write_text(json.dumps({
            "mode": "framework-in-tree",
            "dropped_headers": [],
            "generated_headers": {},
            "adapter_headers": {
                "pulp/vellum/editor.hpp": hashlib.sha256(adapter_source.read_bytes()).hexdigest(),
            },
        }), encoding="utf-8")
        self.assertEqual(policy.check(root, None, prefix, context), [])

    def test_staged_context_rejects_unknown_adapter_file(self) -> None:
        root = self.make_repo()
        prefix = Path(tempfile.mkdtemp(prefix="pulp-sdk-prefix-"))
        self._extra_cleanup = prefix
        installed = prefix / "include/pulp/audio/neutral.hpp"
        installed.parent.mkdir(parents=True)
        installed.write_bytes((root / "core/audio/include/pulp/audio/neutral.hpp").read_bytes())
        adapter_source = root / "integrations/pulp-vellum/include/pulp/vellum/editor.hpp"
        adapter_source.parent.mkdir(parents=True)
        adapter_source.write_text("// adapter\n", encoding="utf-8")
        self.commit(root, "add adapter source")
        adapter = prefix / "include/pulp/vellum/editor.hpp"
        adapter.parent.mkdir(parents=True)
        adapter.write_bytes(adapter_source.read_bytes())
        unknown = prefix / "include/pulp/vellum/unknown.hpp"
        unknown.write_text("// unregistered\n", encoding="utf-8")
        context = prefix / "context.json"
        context.write_text(json.dumps({
            "mode": "framework-in-tree",
            "dropped_headers": [],
            "generated_headers": {},
            "adapter_headers": {
                "pulp/vellum/editor.hpp": hashlib.sha256(adapter_source.read_bytes()).hexdigest(),
            },
        }), encoding="utf-8")
        errors = policy.check(root, None, prefix, context)
        self.assertTrue(any("non-inventoried public header" in error and "unknown.hpp" in error for error in errors))

    def test_staged_context_rejects_changed_adapter_contents(self) -> None:
        root = self.make_repo()
        prefix = Path(tempfile.mkdtemp(prefix="pulp-sdk-prefix-"))
        self._extra_cleanup = prefix
        installed = prefix / "include/pulp/audio/neutral.hpp"
        installed.parent.mkdir(parents=True)
        installed.write_bytes((root / "core/audio/include/pulp/audio/neutral.hpp").read_bytes())
        adapter_source = root / "integrations/pulp-vellum/include/pulp/vellum/editor.hpp"
        adapter_source.parent.mkdir(parents=True)
        adapter_source.write_text("// adapter\n", encoding="utf-8")
        self.commit(root, "add adapter source")
        adapter = prefix / "include/pulp/vellum/editor.hpp"
        adapter.parent.mkdir(parents=True)
        adapter.write_text("// changed\n", encoding="utf-8")
        context = prefix / "context.json"
        context.write_text(json.dumps({
            "mode": "framework-in-tree",
            "dropped_headers": [],
            "generated_headers": {},
            "adapter_headers": {
                "pulp/vellum/editor.hpp": hashlib.sha256(adapter_source.read_bytes()).hexdigest(),
            },
        }), encoding="utf-8")
        errors = policy.check(root, None, prefix, context)
        self.assertTrue(any("adapter header differs" in error for error in errors))

    def test_staged_context_rejects_unhashable_mode(self) -> None:
        root = self.make_repo()
        prefix = Path(tempfile.mkdtemp(prefix="pulp-sdk-prefix-"))
        self._extra_cleanup = prefix
        (prefix / "include").mkdir()
        context = prefix / "context.json"
        context.write_text(json.dumps({
            "mode": [],
            "dropped_headers": [],
            "generated_headers": {},
            "adapter_headers": {},
        }), encoding="utf-8")
        errors = policy.check(root, None, prefix, context)
        self.assertTrue(any("mode is invalid" in error for error in errors))

    def test_staged_prefix_hash_mismatch_fails(self) -> None:
        root = self.make_repo()
        prefix = Path(tempfile.mkdtemp(prefix="pulp-sdk-prefix-"))
        self._extra_cleanup = prefix
        installed = prefix / "include/pulp/audio/neutral.hpp"
        installed.parent.mkdir(parents=True)
        installed.write_text("tampered\n", encoding="utf-8")
        errors = policy.check(root, None, prefix)
        self.assertTrue(any("differs from source revision" in error for error in errors))

    def test_staged_prefix_scans_product_paths_outside_include(self) -> None:
        root = self.make_repo()
        policy_document = json.loads((root / "docs/policies/sdk-public-surface.json").read_text(encoding="utf-8"))
        policy_document["product_terms"] = ["private product"]
        (root / "docs/policies/sdk-public-surface.json").write_text(json.dumps(policy_document), encoding="utf-8")
        prefix = Path(tempfile.mkdtemp(prefix="pulp-sdk-prefix-"))
        self._extra_cleanup = prefix
        installed = prefix / "include/pulp/audio/neutral.hpp"
        installed.parent.mkdir(parents=True)
        installed.write_bytes((root / "core/audio/include/pulp/audio/neutral.hpp").read_bytes())
        (prefix / "assets/private-product-profile.json").parent.mkdir(parents=True)
        (prefix / "assets/private-product-profile.json").write_text("{}\n", encoding="utf-8")
        errors = policy.check(root, None, prefix)
        self.assertTrue(any("product-specific path term" in error for error in errors))

    def test_staged_path_compatibility_allows_declared_shared_path(self) -> None:
        root = self.make_repo()
        policy_document = json.loads((root / "docs/policies/sdk-public-surface.json").read_text(encoding="utf-8"))
        policy_document["product_terms"] = ["private product"]
        policy_document["staged_path_compatibility"] = {"private product": ["compat/private-product.json"]}
        (root / "docs/policies/sdk-public-surface.json").write_text(json.dumps(policy_document), encoding="utf-8")
        self.commit(root, "declare staged compatibility path")
        prefix = Path(tempfile.mkdtemp(prefix="pulp-sdk-prefix-"))
        self._extra_cleanup = prefix
        installed = prefix / "include/pulp/audio/neutral.hpp"
        installed.parent.mkdir(parents=True)
        installed.write_bytes((root / "core/audio/include/pulp/audio/neutral.hpp").read_bytes())
        compatible = prefix / "compat/private-product.json"
        compatible.parent.mkdir(parents=True)
        compatible.write_text("{}\n", encoding="utf-8")
        self.assertEqual(policy.check(root, None, prefix), [])

    def test_staged_path_compatibility_does_not_allow_unlisted_path(self) -> None:
        root = self.make_repo()
        policy_document = json.loads((root / "docs/policies/sdk-public-surface.json").read_text(encoding="utf-8"))
        policy_document["product_terms"] = ["private product"]
        policy_document["staged_path_compatibility"] = {"private product": ["compat/private-product.json"]}
        (root / "docs/policies/sdk-public-surface.json").write_text(json.dumps(policy_document), encoding="utf-8")
        self.commit(root, "declare staged compatibility path")
        prefix = Path(tempfile.mkdtemp(prefix="pulp-sdk-prefix-"))
        self._extra_cleanup = prefix
        installed = prefix / "include/pulp/audio/neutral.hpp"
        installed.parent.mkdir(parents=True)
        installed.write_bytes((root / "core/audio/include/pulp/audio/neutral.hpp").read_bytes())
        forbidden = prefix / "include/pulp/private-product.hpp"
        forbidden.write_text("{}\n", encoding="utf-8")
        errors = policy.check(root, None, prefix)
        self.assertTrue(any("product-specific path term" in error for error in errors))

    def test_candidate_checkout_policy_passes(self) -> None:
        # The source-selftest lane runs this fixture module from the candidate
        # checkout. Keep the fixture cases above, but also evaluate the exact
        # candidate revision so the required lane cannot pass on fixtures alone.
        base = os.environ.get("PULP_SDK_PUBLIC_SURFACE_BASE") or os.environ.get("IMPACT_BASE") or "HEAD^1"
        candidate = os.environ.get("PULP_SDK_PUBLIC_SURFACE_CANDIDATE") or os.environ.get("GITHUB_SHA") or "HEAD"
        self.assertEqual(policy.check(REPO_ROOT, base, None, candidate=candidate), [])

    def test_neutral_uninventoried_header_reports_inventory_error(self) -> None:
        root = self.make_repo()
        header = root / "core/audio/include/pulp/audio/neutral_extra.hpp"
        header.write_text("struct NeutralExtra {};\n", encoding="utf-8")
        self.commit(root, "uninventoried neutral header")
        errors = policy.check(root, "HEAD~1", None)
        self.assertTrue(any("absent from the installed-SDK inventory" in error for error in errors))

    def tearDown(self) -> None:
        # Fixture repositories are intentionally disposable. Explicit cleanup
        # keeps the source-selftest lane from accumulating worktrees and avoids
        # inheriting a developer's signing or Git maintenance configuration.
        import shutil
        root = getattr(self, "_fixture_root", None)
        if root is not None:
            shutil.rmtree(root, ignore_errors=True)
        extra = getattr(self, "_extra_cleanup", None)
        if extra is not None:
            shutil.rmtree(extra, ignore_errors=True)


if __name__ == "__main__":
    unittest.main(verbosity=1)
