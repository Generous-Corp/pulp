#!/usr/bin/env python3
import contextlib
import hashlib
import io
import os
import subprocess
import unittest
import unittest.mock
import json
import re
import shutil
import shlex
import tempfile
from pathlib import Path
from argparse import Namespace
from vellum_closure_test_support import fixture_driver, make_sdk, PULP_APPLE_FLAGS
import vellum_closure
from vellum_closure import (
    is_host_absolute,
    ExternalResolver,
    cmd_gate,
    collect_headers,
    fetchcontent_pins,
    external_input_violations,
    edge_key,
    export_metadata,
    os_release_image_name,
    load_allowlist,
    policy_include_forbidden,
    policy_target_forbidden,
    receipt_path_violations,
    unit_header_manifests,
    unit_public_headers,
)

# The test list selects this test on a change to the root file (script_test_inputs.py).
DECLARED_SCRIPT_INPUTS = ("CMakeLists.txt",)



# Edges from the two view umbrellas that the allowlist may admit, by exact
# name and debt. None is admitted: the data plane is a mirrored unit, so no
# view-umbrella edge needs a debt, and a prefix entry that could match one of
# their edges never passes.
VIEW_UMBRELLA_SOURCES = ("pulp-view-native->", "pulp-view-platform->")
VIEW_UMBRELLA_ADMITTED_EDGES: set[tuple[str, str]] = set()


def view_umbrella_edge_admissions(entries):
    """Ids of allowlist entries that would admit a view-umbrella edge unexpectedly."""
    offending = []
    for entry in entries:
        match = entry.get("match", "")
        if entry.get("match_type", "exact") == "prefix":
            if match.startswith(VIEW_UMBRELLA_SOURCES) or any(
                source.startswith(match) for source in VIEW_UMBRELLA_SOURCES
            ):
                offending.append(entry["id"])
            continue
        if not match.startswith(VIEW_UMBRELLA_SOURCES):
            continue
        if entry.get("kind") != "edge" or (match, entry.get("debt_id")) not in VIEW_UMBRELLA_ADMITTED_EDGES:
            offending.append(entry["id"])
    return offending

class ClosurePolicyTests(unittest.TestCase):
    def test_policy_matches_boundaries(self):
        self.assertTrue(policy_target_forbidden("pulp::audio"))
        self.assertTrue(policy_target_forbidden("pulp::format-view"))
        self.assertTrue(policy_target_forbidden("pulp::gpu_audio"))
        self.assertFalse(policy_target_forbidden("pulp::canvas"))
        self.assertFalse(policy_target_forbidden("pulp::audiofx"))

    def test_include_policy_negative_control(self):
        self.assertTrue(policy_include_forbidden("pulp/audio/buffer.hpp"))
        self.assertTrue(policy_include_forbidden("pulp/content/registry.hpp"))
        self.assertFalse(policy_include_forbidden("pulp/canvas/canvas.hpp"))
        self.assertFalse(policy_include_forbidden("pulp/audiofx/effect.hpp"))

    def test_unknown_build_tree_input_is_rejected(self):
        manifest = {
            "source_root": ".",
            "external_inputs": [{
                "path": "@build/_deps/rogue-src/include/should-export.hpp",
                "source": "build-tree",
                "pin": "unresolved",
            }],
        }
        self.assertTrue(external_input_violations(manifest))

    def test_receipt_paths_have_no_host_absolute_values(self):
        self.assertEqual(receipt_path_violations({
            "files": [{"pulp_path": "core/canvas/canvas.cpp", "mirror_path": "mirror/core/canvas/canvas.cpp"}],
            "external_inputs": [{"path": "@build/_deps/choc-src/include/choc.hpp"}],
            "generated_inputs": [{"path": "@build/core/runtime/generated/build_info.hpp", "producer_paths": ["core/runtime/CMakeLists.txt"]}],
        }), [])
        self.assertTrue(receipt_path_violations({"files": [{"pulp_path": "/Users/agent/build/rogue.hpp"}]}))

    def test_every_forbidden_form_derives_from_the_shared_policy(self):
        import vellum_closure
        import vellum_policy
        names = vellum_policy.names()
        self.assertTrue({"gpu_audio", "music"} <= set(names))
        self.assertEqual(vellum_closure.FORBIDDEN_ROOTS, vellum_policy.roots())
        for name in names:
            stem = name.replace("_", "-")
            with self.subTest(name=name):
                self.assertTrue(vellum_closure.policy_target_forbidden(f"pulp-{stem}"))
                self.assertTrue(vellum_closure.policy_target_forbidden(f"pulp::{stem}"))
                self.assertTrue(vellum_closure.policy_include_forbidden(f"pulp/{name}/x.hpp"))
                self.assertTrue(vellum_closure.FORBIDDEN_CMAKE_TARGET.search(f"target_link_libraries(x PUBLIC pulp::{stem})"))
        for allowed in ("pulp-canvas", "pulp::view-core", "pulp-state", "SkiaLib", "absl_graphcycles_internal"):
            self.assertFalse(vellum_closure.policy_target_forbidden(allowed), allowed)
        self.assertFalse(vellum_closure.policy_include_forbidden("pulp/canvas/canvas.hpp"))
        table = json.loads((REPO_ROOT / "tools/scripts/vellum_mirror_edge_patterns.json").read_text(encoding="utf-8"))
        product_include = re.compile(table["content_patterns"]["mirror-product-include"])
        product_symbol = re.compile(table["content_patterns"]["mirror-product-symbol"])
        for name in names:
            with self.subTest(mirror=name):
                self.assertTrue(product_include.search(f"#include <pulp/{name}/x.hpp>"))
                self.assertTrue(product_symbol.search(f"pulp::{name}::thing"))
                self.assertTrue(product_symbol.search(f"pulp-{name.replace('_', '-')}"))

    def test_the_policy_names_exactly_the_retained_subsystems(self):
        # Pinned so dropping a row from vellum_policy.json, which would unforbid
        # that subsystem in every boundary check at once, fails here.
        import vellum_policy
        self.assertEqual(vellum_policy.POLICY, REPO_ROOT / "tools/scripts/vellum_policy.json")
        self.assertEqual(vellum_policy.names(), (
            "audio", "content", "format", "gpu_audio", "graph", "host", "midi",
            "music", "playback", "sample_bank_manifest", "signal", "timebase",
        ))

    def test_policy_loader_rejects_malformed_tables(self):
        import vellum_policy
        cases = [
            ({"schema": "other", "forbidden_subsystems": [{"name": "audio"}]}, "schema"),
            ({"schema": vellum_policy.SCHEMA, "forbidden_subsystems": []}, "non-empty"),
            ({"schema": vellum_policy.SCHEMA, "forbidden_subsystems": [{"name": "audio"}, {"name": "audio"}]}, "duplicate"),
            ({"schema": vellum_policy.SCHEMA, "forbidden_subsystems": [{"name": "Gpu-Audio"}]}, "invalid"),
            ({"schema": vellum_policy.SCHEMA, "forbidden_subsystems": [{"name": "content", "include_dirs": "x"}]}, "include_dirs"),
        ]
        for payload, message in cases:
            with self.subTest(message=message), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "policy.json"
                path.write_text(json.dumps(payload), encoding="utf-8")
                with self.assertRaisesRegex(SystemExit, message):
                    vellum_policy.load(path)

    def test_edge_allowlist_keeps_audio_targets_distinct(self):
        self.assertEqual(edge_key("pulp-design-import", "pulp-audio"), "pulp-design-import->pulp-audio")
        self.assertEqual(edge_key("pulp-design-import", "pulp::view-audio"), "pulp-design-import->pulp-view-audio")
        entries = load_allowlist(__import__("pathlib").Path(__file__).with_name("vellum_closure_allowlist.json"))
        self.assertFalse(any(e["kind"] == "edge" and e["match"] == "pulp-design-import->pulp-view-audio" for e in entries))
        self.assertFalse(any(e["kind"] == "target" for e in entries))

    def test_include_allowlist_is_edge_specific(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            source = root / "core/platform/src/android/jni_motion.cpp"
            source.parent.mkdir(parents=True)
            source.write_text("#include <pulp/audio/secret.hpp>\n", encoding="utf-8")
            manifest = root / "manifest.json"
            manifest.write_text(json.dumps({
                "schema": "pulp.vellum.closure.v1", "source_root": str(root),
                "files": ["core/platform/src/android/jni_motion.cpp"],
                "targets": [],
            }), encoding="utf-8")
            args = Namespace(
                manifest=[str(manifest)], allow=[],
                allow_include_edge=[("core/platform/src/android/jni_motion.cpp", "pulp/view/motion.hpp")],
                allow_include_prefix=[], allow_root_prefix=[], report_only=False,
                allowlist=None, generate=False, unit_manifest=None, target=None,
                source_root=None, build_dir=None,
            )
            self.assertEqual(__import__("vellum_closure").cmd_gate(args), 1)


def gate_args(manifest, allowlist=None):
    return Namespace(
        manifest=[str(manifest)], allow=[], allow_include_edge=[],
        allow_include_prefix=[], allow_root_prefix=[], report_only=False,
        allowlist=str(allowlist) if allowlist else None, generate=False, unit_manifest=None,
        target=None, source_root=None, build_dir=None,
    )


def run_gate(manifest, allowlist=None):
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        rc = cmd_gate(gate_args(manifest, allowlist))
    return rc, out.getvalue()


class EdgeAllowlistTests(unittest.TestCase):
    """A view-audio debt entry must never admit a pulp-audio link."""

    def test_audio_link_is_not_covered_by_view_audio_entry(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            manifest = root / "manifest.json"
            manifest.write_text(json.dumps({
                "schema": "pulp.vellum.closure.v1", "source_root": str(root), "files": [], "external_inputs": [],
                "targets": [{"name": "pulp-view-native", "link_targets": ["pulp-audio"]}],
            }), encoding="utf-8")
            allowlist = root / "allowlist.json"
            allowlist.write_text(json.dumps({
                "schema": "pulp.vellum.closure.allowlist.v1",
                "entries": [{"id": "view-audio", "owner": "test", "debt_id": "test", "kind": "edge",
                             "match": "pulp-view-native->pulp-view-audio", "exit_criterion": "test"}],
            }), encoding="utf-8")
            rc, out = run_gate(manifest, allowlist)
            self.assertEqual(rc, 1)
            self.assertIn("forbidden link pulp-view-native -> pulp-audio", out)
            self.assertIn("allowlist entry unused: view-audio", out)


class ImportDirectiveTests(unittest.TestCase):
    """Objective-C ``#import`` is an include edge for the gate and the collector."""

    def planted_gate(self, directive):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            source = root / "core/canvas/platform/mac/cg_canvas.mm"
            source.parent.mkdir(parents=True)
            source.write_text(f"{directive} <pulp/audio/buffer.hpp>\n", encoding="utf-8")
            manifest = root / "manifest.json"
            manifest.write_text(json.dumps({
                "schema": "pulp.vellum.closure.v1", "source_root": str(root), "files": ["core/canvas/platform/mac/cg_canvas.mm"],
                "targets": [], "external_inputs": [],
            }), encoding="utf-8")
            return run_gate(manifest)

    def test_import_of_forbidden_header_fails(self):
        rc, out = self.planted_gate("#import")
        self.assertEqual(rc, 1)
        self.assertIn("forbidden include core/canvas/platform/mac/cg_canvas.mm:1: pulp/audio/buffer.hpp", out)

    def test_include_of_forbidden_header_fails(self):
        rc, _out = self.planted_gate("#include")
        self.assertEqual(rc, 1)

    def test_header_collection_follows_import(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            (root / "a.mm").write_text('#import "b.hpp"\n', encoding="utf-8")
            (root / "b.hpp").write_text("", encoding="utf-8")
            found = collect_headers({root / "a.mm"}, [], root)
            self.assertIn(root / "b.hpp", found)


REPO_ROOT = Path(__file__).resolve().parents[2]
CHOC_PATH = "@build/_deps/choc-src/include/choc/value_tree/value_tree.h"


class ExternalInputBranchTests(unittest.TestCase):
    """Each provenance branch is exercised by changing one field of a valid row."""

    def setUp(self):
        self.expected = fetchcontent_pins(REPO_ROOT)["choc"]

    def violations(self, **changes):
        row = {"path": CHOC_PATH, "source": self.expected["source"], "pin": self.expected["pin"]}
        row.update(changes)
        return external_input_violations({"source_root": str(REPO_ROOT), "external_inputs": [row]})

    def test_valid_row_passes(self):
        self.assertEqual(self.violations(), [])

    def test_wrong_repository_is_rejected(self):
        found = self.violations(source="https://github.com/example/choc.git")
        self.assertEqual(len(found), 1)
        self.assertIn("repository mismatch", found[0])

    def test_short_pin_is_rejected(self):
        found = self.violations(pin=self.expected["pin"][:12])
        self.assertEqual(len(found), 1)
        self.assertIn("full 40-hex SHA", found[0])

    def test_non_hex_pin_is_rejected(self):
        found = self.violations(pin="z" * 40)
        self.assertEqual(len(found), 1)
        self.assertIn("full 40-hex SHA", found[0])

    def test_different_full_pin_is_rejected(self):
        other = "0" * 40 if self.expected["pin"] != "0" * 40 else "1" * 40
        found = self.violations(pin=other)
        self.assertEqual(len(found), 1)
        self.assertIn("pin mismatch", found[0])

    def test_unknown_dependency_is_rejected(self):
        found = self.violations(path="@build/_deps/rogue-src/include/rogue.hpp")
        self.assertEqual(len(found), 1)
        self.assertIn("unknown FetchContent", found[0])

    def test_build_tree_source_is_rejected(self):
        found = self.violations(source="build-tree")
        self.assertEqual(len(found), 1)
        self.assertIn("unresolved build-tree", found[0])

    def test_unresolved_pin_is_rejected(self):
        found = self.violations(pin="unresolved")
        self.assertEqual(len(found), 1)
        self.assertIn("unresolved build-tree", found[0])


class EveryExternalRowTests(unittest.TestCase):
    """Provenance holds for every external row, not only ``@build/_deps`` ones."""

    def setUp(self):
        from vellum_closure import fetchcontent_pins
        self.pins = fetchcontent_pins(REPO_ROOT)

    def check(self, row):
        return external_input_violations({"source_root": str(REPO_ROOT), "external_inputs": [row]})

    def test_shared_cache_host_path_is_rejected(self):
        found = self.check({
            "path": "/Users/agent/Library/Caches/Pulp/fetchcontent-src/sdl3-release-3.2.12/include/SDL3/SDL.h",
            "source": self.pins["sdl3"]["source"], "pin": self.pins["sdl3"]["pin"],
        })
        self.assertTrue(any("host path" in v for v in found), found)

    def test_unresolved_toolchain_input_outside_build_tree_is_rejected(self):
        found = self.check({"path": "/Users/agent/.cache/pulp/skia/x/include/core/SkCanvas.h",
                            "source": "build-tree", "pin": "unresolved"})
        self.assertTrue(found)

    def test_tag_pin_is_rejected(self):
        found = self.check({"path": "@external/sdl3/release-3.2.12/include/SDL3/SDL.h",
                            "source": self.pins["sdl3"]["source"], "pin": "release-3.2.12"})
        self.assertTrue(any("full 40-hex" in v for v in found), found)

    def test_forged_commit_for_former_tag_dependency_is_rejected(self):
        commit = self.pins["sdl3"]["pin"]
        self.assertRegex(commit, r"^([0-9a-f]{64}|[0-9a-f]{40})$")
        row = {"path": f"@external/sdl3/{commit}/include/SDL3/SDL.h", "source": self.pins["sdl3"]["source"], "pin": commit, "sha256": "a" * 64}
        self.assertEqual(self.check(row), [])
        forged = "0" * 40
        found = self.check({**row, "path": f"@external/sdl3/{forged}/include/SDL3/SDL.h", "pin": forged})
        self.assertTrue(any("pin mismatch" in v for v in found), found)

    def test_closure_dependencies_carry_checked_in_commits(self):
        for name in ("sdl3", "yaml-cpp", "yoga", "sheenbidi", "choc", "brotli", "highway", "woff2", "mbed tls"):
            self.assertRegex(self.pins[name]["pin"], r"^([0-9a-f]{64}|[0-9a-f]{40})$", name)
        self.assertEqual(self.pins["sheenbidi"]["pin"], "cfe430e7375a7845b679adae9d51dac6deaa8858")

    def test_dependency_known_only_by_tag_is_rejected(self):
        pins = {"tagonly": {"source": "https://example.invalid/t.git", "pin": "v1.0"}}
        with unittest.mock.patch("vellum_closure.fetchcontent_pins", return_value=pins):
            found = external_input_violations({"source_root": str(REPO_ROOT), "external_inputs": [
                {"path": "@external/tagonly/" + "a" * 40 + "/t.h", "source": pins["tagonly"]["source"], "pin": "a" * 40, "sha256": "a" * 64}]})
        self.assertTrue(any("no checked-in 40-hex commit" in v for v in found), found)

    def test_path_pin_must_match_pin_field(self):
        pin = self.pins["choc"]["pin"]
        row = {"path": "@external/choc/" + "0" * 40 + "/include/choc.h", "source": self.pins["choc"]["source"], "pin": pin, "sha256": "a" * 64}
        self.assertTrue(any("path pin" in v for v in self.check(row)))

    def test_patched_row_needs_patch_identity_and_digest(self):
        from vellum_closure import PATCH_RECIPE_ID, PATCH_RECIPE_FORMULA, patch_id, patch_set_source, patch_replay
        pin = self.pins["choc"]["pin"]
        key = __import__("hashlib").sha256((REPO_ROOT / "tools/cmake/PulpPatchChoc.cmake").read_bytes()).hexdigest()
        patch_set = patch_set_source(REPO_ROOT, key)
        patch = patch_id(key, "", "c" * 64)
        row = {"path": f"@external/choc/{pin}+patch-{patch[:16]}/choc/text/choc_JSON.h", "source": self.pins["choc"]["source"],
               "pin": pin, "patched": True, "patch": patch, "sha256": "d" * 64, "patch_set": patch_set,
               "base_modification": "", "copy_tree": "c" * 64, "patch_recipe": {"id": PATCH_RECIPE_ID, "formula": PATCH_RECIPE_FORMULA,
                                                              "replay": patch_replay(REPO_ROOT / patch_set["pulp_path"], patch_set["pulp_blob"])}}
        self.assertEqual(self.check(row), [])
        self.assertTrue(self.check({k: v for k, v in row.items() if k != "sha256"}))
        self.assertTrue(any("path pin" in v for v in self.check({**row, "path": f"@external/choc/{pin}/choc/text/choc_JSON.h"})))
        self.assertTrue(any("recompute" in v for v in self.check({**row, "copy_tree": "e" * 64})))
        self.assertTrue(any("provenance" in v for v in self.check({k: v for k, v in row.items() if k != "patch_set"})))
        forged_label = {**row, "patch": "d" * 64, "path": f"@external/choc/{pin}+patch-dddddddddddddddd/choc/text/choc_JSON.h"}
        self.assertTrue(any("recompute" in v for v in self.check(forged_label)))
        replay = row["patch_recipe"]["replay"]
        self.assertEqual(replay["functions"], ["pulp_patch_choc_v8", "pulp_patch_choc_json_number_exponent",
                                              "pulp_patch_choc_json_number_token_hook",
                                              "pulp_patch_choc_json_bounded_input",
                                              "pulp_patch_choc_json_whole_strings",
                                              "pulp_patch_choc_quickjs_msvc_stack_check",
                                              "pulp_patch_choc_file_watcher",
                                              "pulp_patch_choc_wav_extensible_container_bits",
                                              "pulp_patch_choc_wav_block_align_bounds",
                                              "pulp_patch_choc_wav_bounded_metadata_reads"])
        reordered = {**row, "patch_recipe": {**row["patch_recipe"], "replay": {**replay, "functions": list(reversed(replay["functions"]))}}}
        self.assertTrue(any("in order" in v for v in self.check(reordered)))
        other_blob = {**row, "patch_recipe": {**row["patch_recipe"], "replay": {**replay, "patch_set_blob": "0" * 40}}}
        self.assertTrue(any("complete replay" in v for v in self.check(other_blob)))
        no_replay = {**row, "patch_recipe": {k: v for k, v in row["patch_recipe"].items() if k != "replay"}}
        self.assertTrue(any("complete replay" in v for v in self.check(no_replay)))
        clean = {"path": f"@external/choc/{pin}/choc/text/choc_JSON.h", "source": self.pins["choc"]["source"], "pin": pin, "sha256": "d" * 64}
        self.assertTrue(any("carries patch fields" in v for v in self.check({**clean, "patch": patch})))

    def test_row_without_dependency_identity_is_rejected(self):
        found = self.check({"path": "vendor/rogue.h", "source": self.pins["choc"]["source"], "pin": self.pins["choc"]["pin"]})
        self.assertTrue(any("no dependency identity" in v for v in found), found)

    def test_skia_row_needs_a_manifest_release_asset(self):
        skia = self.pins["skia"]
        row = {"path": f"@external/skia/{skia['pin']}/build/include/core/SkCanvas.h", "source": skia["source"],
               "pin": skia["pin"], "asset_sha256": skia["assets"][0], "sha256": "a" * 64}
        self.assertEqual(self.check(row), [])
        self.assertTrue(any("release asset" in v for v in self.check(row | {"asset_sha256": "f" * 64})))

    def test_npm_row_must_carry_its_lockfile_digest(self):
        lock = REPO_ROOT / "tools/import-design/jsx-runtime/package-lock.json"
        pin = "sha256:" + __import__("hashlib").sha256(lock.read_bytes()).hexdigest()
        row = {"path": "tools/import-design/jsx-runtime/node_modules/x", "source": "npm", "pin": pin}
        self.assertEqual(self.check(row), [])
        self.assertTrue(self.check(row | {"pin": "sha256:" + "0" * 64}))
        self.assertTrue(self.check(row | {"path": "anything/x.h"}))

    def test_system_row_needs_ownership_and_content_digest(self):
        row = {"path": "@system/libfreetype-dev/2.13.2/freetype2/ft2build.h", "source": "system", "pin": "2.13.2",
               "package": "libfreetype-dev", "provider": "dpkg", "sha256": "a" * 64}
        self.assertEqual(self.check(row), [])
        self.assertTrue(self.check(row | {"pin": "27"}))
        self.assertTrue(self.check({k: v for k, v in row.items() if k != "sha256"}))

    def test_planted_unowned_system_row_is_rejected(self):
        planted = {"path": "@system/freetype2/anything/x.h", "source": "system", "pin": "anything",
                   "package": "freetype2", "provider": "os-release", "sha256": "a" * 64}
        self.assertTrue(any("ownership" in v for v in self.check(planted)))


class ClosureHostPathTests(unittest.TestCase):
    def test_include_dirs_anywhere_in_a_closure_are_checked(self):
        self.assertTrue(receipt_path_violations({"public_include_dirs": ["/Users/agent/.cache/pulp/skia/x/include"]}))
        self.assertTrue(receipt_path_violations({"targets": [{"include_dirs": ["C:/Users/agent/cache"]}]}))
        self.assertEqual(receipt_path_violations({
            "source_root": "/Users/agent/pulp", "build_dir": "/Users/agent/pulp/build",
            "public_include_dirs": ["core/view/include", "@external/skia/" + "a" * 40 + "/build/include", "@system/freetype2/26.1.20"],
            "external_inputs": [{"source": "https://github.com/libsdl-org/SDL.git"}],
        }), [])

    def test_embedded_host_paths_are_rejected(self):
        for value in ("@external/brotli/" + "a" * 40 + "//Users/x/c.c", "-I/Users/me", "PATH:/Users/me",
                      "$HOME/.cache/pulp", "${HOME}/x", "@external/choc/" + "a" * 40 + "/../../etc/passwd",
                      "%USERPROFILE%\\cache"):
            self.assertTrue(receipt_path_violations({"compile_definitions": [value]}), value)

    def test_gate_rejects_host_path_in_public_include_dirs(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            manifest = root / "manifest.json"
            manifest.write_text(json.dumps({
                "schema": "pulp.vellum.closure.v1", "source_root": str(root), "files": [], "targets": [],
                "external_inputs": [], "public_include_dirs": ["/Users/agent/Library/Caches/Pulp/fetchcontent-src/yoga-v3.2.1"],
            }), encoding="utf-8")
            rc, out = run_gate(manifest)
            self.assertEqual(rc, 1)
            self.assertIn("host path in public_include_dirs", out)


def git(checkout, *args):
    return subprocess.check_output(["git", "-C", str(checkout), "-c", "user.email=t@t", "-c", "user.name=t", *args],
                                   text=True, encoding="utf-8").strip()


class ResolverTests(unittest.TestCase):
    """A row's pin and digest describe the bytes that were compiled."""

    SOURCE = "https://example.invalid/dep.git"

    @staticmethod
    def make_checkout(root, name="dep", object_format=None):
        checkout = root / f"cache/{name}-v1"
        (checkout / "include").mkdir(parents=True)
        (checkout / "include/a.h").write_text("int a;\n", encoding="utf-8")
        init = ["git", "init", "-q"]
        if object_format:
            init.append(f"--object-format={object_format}")
        init.append(str(checkout))
        subprocess.run(init, check=True)
        git(checkout, "add", ".")
        git(checkout, "commit", "-qm", "base")
        build = root / "build"
        build.mkdir()
        (build / "CMakeCache.txt").write_text(f"FETCHCONTENT_SOURCE_DIR_{name.upper()}:PATH={checkout}\n", encoding="utf-8")
        return checkout, build, git(checkout, "rev-parse", "HEAD")

    def resolver(self, root, build, pin):
        return ExternalResolver(root, build, {"dep": {"source": self.SOURCE, "pin": pin}})

    def test_clean_checkout_at_its_pin_is_recorded_with_content_digest(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            checkout, build, head = self.make_checkout(root)
            row = self.resolver(root, build, head).identify(str(checkout / "include/a.h"))
            digest = __import__("hashlib").sha256(b"int a;\n").hexdigest()
            self.assertEqual(row, {"path": f"@external/dep/{head}/include/a.h", "source": self.SOURCE, "pin": head, "sha256": digest})

    def test_checkout_under_configured_fetchcontent_base_is_recognized(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            checkout, build, pin = self.make_checkout(root)
            base = root / "fc"
            base.mkdir()
            checkout = checkout.rename(base / "dep-src")
            (build / "CMakeCache.txt").write_text(f"FETCHCONTENT_BASE_DIR:PATH={base}\n", encoding="utf-8")
            row = self.resolver(root, build, pin).identify(str(checkout / "include/a.h"))
            self.assertEqual(row["path"], f"@external/dep/{pin}/include/a.h")
            self.assertEqual(row["sha256"], hashlib.sha256((checkout / "include/a.h").read_bytes()).hexdigest())

    def test_checkout_moved_past_its_pin_is_unresolved(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            checkout, build, base = self.make_checkout(root)
            (checkout / "include/b.h").write_text("", encoding="utf-8")
            git(checkout, "add", ".")
            git(checkout, "commit", "-qm", "next")
            row = self.resolver(root, build, base).identify(str(checkout / "include/a.h"))
            self.assertEqual(row["pin"], "unresolved")

    def make_patched_copy(self, root, build, checkout, body="int a_patched;\n"):
        patch_file = root / "tools/cmake/PulpPatchDep.cmake"
        patch_file.parent.mkdir(parents=True, exist_ok=True)
        patch_file.write_text('function(pulp_patch_dep dir)\n    file(WRITE "${dir}/include/a.h" "int a_patched;\\n")\nendfunction()\n',
                              encoding="utf-8")
        key = __import__("hashlib").sha256(patch_file.read_bytes()).hexdigest()
        copy = build / "_deps/pulp-mutable-dep-src"
        (copy / "include").mkdir(parents=True, exist_ok=True)
        (copy / "include/a.h").write_text(body, encoding="utf-8")
        (copy / ".pulp-source-key").write_text(f"{checkout}\n{key}\n", encoding="utf-8")
        return copy, key

    def test_modified_checkout_is_never_recorded_clean(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            checkout, build, head = self.make_checkout(root)
            (checkout / "include/a.h").write_text("int patched;\n", encoding="utf-8")
            row = self.resolver(root, build, head).identify(str(checkout / "include/a.h"))
            self.assertEqual(row["pin"], "unresolved")
            self.assertNotIn("patched", row)

    def test_direct_fetch_checkout_with_pulp_patch_is_portable(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            checkout, build, head = self.make_checkout(root)
            patch_file = root / "tools/cmake/PulpPatchDep.cmake"
            patch_file.parent.mkdir(parents=True, exist_ok=True)
            patch_file.write_text(
                'function(pulp_patch_dep dir)\n'
                '    file(WRITE "${dir}/include/a.h" "int patched;\\n")\n'
                'endfunction()\n', encoding="utf-8")
            (checkout / "include/a.h").write_text("int patched;\n", encoding="utf-8")
            row = self.resolver(root, build, head).identify(str(checkout / "include/a.h"))
            self.assertTrue(row["path"].startswith(f"@external/dep/{head}+patch-"))
            self.assertEqual(row["sha256"], hashlib.sha256(b"int patched;\n").hexdigest())
            self.assertEqual(row["patch_set"]["pulp_path"], "tools/cmake/PulpPatchDep.cmake")

    def test_untracked_file_in_clean_checkout_is_unresolved(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            checkout, build, head = self.make_checkout(root)
            (checkout / "include/extra.h").write_text("", encoding="utf-8")
            row = self.resolver(root, build, head).identify(str(checkout / "include/extra.h"))
            self.assertEqual(row["pin"], "unresolved")

    def test_copy_without_git_is_unresolved(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            checkout, build, head = self.make_checkout(root)
            __import__("shutil").rmtree(checkout / ".git")
            row = self.resolver(root, build, head).identify(str(checkout / "include/a.h"))
            self.assertEqual(row["pin"], "unresolved")

    def test_patched_row_records_and_recomputes_its_patch_inputs(self):
        from vellum_closure import PATCH_RECIPE_ID, patch_id, patch_violations
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            checkout, build, head = self.make_checkout(root)
            copy, key = self.make_patched_copy(root, build, checkout)
            row = self.resolver(root, build, head).identify(str(copy / "include/a.h"))
            self.assertTrue(row.get("patched"), row)
            self.assertEqual(row["patch_set"]["pulp_path"], "tools/cmake/PulpPatchDep.cmake")
            self.assertEqual(row["patch_set"]["key"], key)
            self.assertEqual(row["patch_set"]["pulp_blob"], git(checkout, "hash-object", str(root / "tools/cmake/PulpPatchDep.cmake")))
            self.assertEqual(row["base_modification"], "")
            self.assertEqual(row["patch_recipe"]["id"], PATCH_RECIPE_ID)
            self.assertEqual(row["patch_recipe"]["replay"]["functions"], ["pulp_patch_dep"])
            self.assertEqual(row["patch_recipe"]["replay"]["patch_set_blob"], row["patch_set"]["pulp_blob"])
            self.assertEqual(row["patch"], patch_id(row["patch_set"]["key"], row["base_modification"], row["copy_tree"]))
            self.assertEqual(row["path"], f"@external/dep/{head}+patch-{row['patch'][:16]}/include/a.h")
            self.assertEqual(patch_violations(row, root), [])
            for field, value in (("copy_tree", "e" * 64), ("base_modification", "e" * 64), ("patch", "e" * 64)):
                self.assertTrue(any("recompute" in v for v in patch_violations({**row, field: value}, root)), field)
            tampered_key = {**row, "patch_set": {**row["patch_set"], "key": "e" * 64}}
            self.assertTrue(patch_violations(tampered_key, root))
            tampered_blob = {**row, "patch_set": {**row["patch_set"], "pulp_blob": "0" * 40}}
            self.assertTrue(any("key and blob" in v for v in patch_violations(tampered_blob, root)))
            for field in ("patch_set", "copy_tree", "base_modification", "patch_recipe"):
                self.assertTrue(any("provenance" in v for v in patch_violations({k: v for k, v in row.items() if k != field}, root)), field)
            (copy / ".pulp-source-key").write_text(f"{checkout}\n{'d' * 64}\n", encoding="utf-8")
            unknown = self.resolver(root, build, head).identify(str(copy / "include/a.h"))
            self.assertEqual(unknown["pin"], "unresolved")

    def test_sha256_patch_set_uses_repository_blob_format(self):
        from vellum_closure import (
            PATCH_RECIPE_FORMULA,
            PATCH_RECIPE_ID,
            git_blob_id,
            git_object_format,
            patch_id,
            patch_replay,
            patch_set_source,
            patch_violations,
        )
        with tempfile.TemporaryDirectory() as td:
            repo = Path(td) / "source"
            (repo / "tools/cmake").mkdir(parents=True)
            patch = repo / "tools/cmake/PulpPatchDep.cmake"
            patch.write_text("function(pulp_patch_dep dir)\nendfunction()\n", encoding="utf-8")
            subprocess.run(["git", "init", "-q", "--object-format=sha256", str(repo)], check=True)
            git(repo, "add", ".")
            git(repo, "commit", "-qm", "patch")
            self.assertEqual(git_object_format(repo), "sha256")
            key = hashlib.sha256(patch.read_bytes()).hexdigest()
            patch_set = patch_set_source(repo, key)
            self.assertIsNotNone(patch_set)
            expected = git(repo, "hash-object", str(patch))
            self.assertEqual(patch_set["pulp_blob"], expected)
            self.assertEqual(patch_set["pulp_blob"], git_blob_id(patch.read_bytes(), "sha256"))
            row = {
                "path": "@external/dep/" + "a" * 40 + "+patch-" + patch_id(key, "", "c" * 64)[:16] + "/include/a.h",
                "patch": patch_id(key, "", "c" * 64),
                "patch_set": patch_set,
                "base_modification": "",
                "copy_tree": "c" * 64,
                "patch_recipe": {
                    "id": PATCH_RECIPE_ID,
                    "formula": PATCH_RECIPE_FORMULA,
                    "replay": patch_replay(patch, patch_set["pulp_blob"]),
                },
            }
            self.assertEqual(patch_violations(row, repo), [])

    def test_base_working_tree_does_not_affect_the_patched_identity(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            checkout, build, head = self.make_checkout(root)
            copy, _key = self.make_patched_copy(root, build, checkout)
            before = self.resolver(root, build, head).identify(str(copy / "include/a.h"))
            self.assertTrue(before.get("patched"), before)
            (checkout / ".DS_Store").write_bytes(b"\0finder")
            (checkout / ".git/info/exclude").write_text("*.o\n", encoding="utf-8")
            (checkout / "stale.o").write_text("", encoding="utf-8")
            (checkout / "include/a.h").write_text("int a_patched;\nint stacked_patch;\n", encoding="utf-8")
            after = self.resolver(root, build, head).identify(str(copy / "include/a.h"))
            self.assertTrue(after.get("patched"), after)
            self.assertEqual((after["copy_tree"], after["patch"]), (before["copy_tree"], before["patch"]))

    def test_line_ending_converting_checkout_is_not_identified(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            checkout, build, head = self.make_checkout(root)
            self.assertEqual(self.resolver(root, build, head).identify(str(checkout / "include/a.h"))["pin"], head)
            git(checkout, "config", "core.autocrlf", "true")
            self.assertEqual(self.resolver(root, build, head).identify(str(checkout / "include/a.h"))["pin"], "unresolved")

    def test_copy_tree_digest_is_host_independent(self):
        rows = []
        for _ in range(2):
            with tempfile.TemporaryDirectory() as td:
                root = Path(td).resolve()
                checkout, build, head = self.make_checkout(root)
                copy, _key = self.make_patched_copy(root, build, checkout)
                (copy / "include/nested").mkdir()
                (copy / "include/nested/z.h").write_text("z\n", encoding="utf-8")
                rows.append((self.resolver(root, build, head).identify(str(copy / "include/a.h")), root))
        (first, first_root), (second, second_root) = rows
        self.assertNotEqual(first_root, second_root)
        self.assertEqual(first["copy_tree"], second["copy_tree"])
        self.assertEqual(first["patch"], second["patch"])

    def test_assume_unchanged_edit_is_not_recorded_clean(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            checkout, build, head = self.make_checkout(root)
            (checkout / "include/a.h").write_text("int hidden;\n", encoding="utf-8")
            git(checkout, "update-index", "--assume-unchanged", "include/a.h")
            self.assertEqual(git(checkout, "diff", "HEAD"), "")
            row = self.resolver(root, build, head).identify(str(checkout / "include/a.h"))
            self.assertEqual(row["pin"], "unresolved")

    def test_edit_to_patched_build_copy_is_not_recorded_patched(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            checkout, build, head = self.make_checkout(root)
            copy, _key = self.make_patched_copy(root, build, checkout)
            self.assertTrue(self.resolver(root, build, head).identify(str(copy / "include/a.h")).get("patched"))
            (copy / "include/a.h").write_text("int a_patched;\nint local_edit;\n", encoding="utf-8")
            row = self.resolver(root, build, head).identify(str(copy / "include/a.h"))
            self.assertEqual(row["pin"], "unresolved")
            self.assertIn("patch set replayed", row["reason"])

    def test_gate_rejects_clean_claim_for_patched_bytes(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            checkout, build, head = self.make_checkout(root)
            pins = {"dep": {"source": self.SOURCE, "pin": head}}
            clean = __import__("hashlib").sha256(b"int a;\n").hexdigest()
            row = {"path": f"@external/dep/{head}/include/a.h", "source": self.SOURCE, "pin": head, "sha256": clean}
            data = {"source_root": str(root), "build_dir": str(build), "external_inputs": [row]}
            with unittest.mock.patch("vellum_closure.fetchcontent_pins", return_value=pins):
                self.assertEqual(external_input_violations(data), [])
                stripped = {**data, "external_inputs": [{**row, "sha256": __import__("hashlib").sha256(b"int patched;\n").hexdigest()}]}
                found = external_input_violations(stripped)
            self.assertTrue(any("differ from its pinned commit" in v for v in found), found)

    def test_manifest_reconfigures_when_the_file_api_reply_is_missing(self):
        from vellum_closure import ensure_codemodel_reply
        with tempfile.TemporaryDirectory() as td:
            with unittest.mock.patch("vellum_closure.subprocess.run") as cmake:
                ensure_codemodel_reply("src", td)
                self.assertEqual(cmake.call_args.args[0], ["cmake", "-S", "src", "-B", td])
                reply = Path(td) / ".cmake/api/v1/reply"
                reply.mkdir(parents=True)
                (reply / "index-1.json").write_text("{}", encoding="utf-8")
                cmake.reset_mock()
                ensure_codemodel_reply("src", td)
                cmake.assert_not_called()

    def test_skia_file_must_match_its_generation_receipt(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            asset = "e" * 64
            gen = root / f"skia/linux-x64-{asset}-receipt-v3"
            (gen / "build/include").mkdir(parents=True)
            (gen / "build/include/SkCanvas.h").write_text("canvas\n", encoding="utf-8")
            digest = __import__("hashlib").sha256(b"canvas\n").hexdigest()
            (gen / ".skia-asset-sha256").write_text(asset + "\n", encoding="utf-8")
            (gen / ".skia-generation-manifest.json").write_text(json.dumps({
                "asset_sha256": asset, "files": [{"path": "build/include/SkCanvas.h", "sha256": digest, "size": 7}]}), encoding="utf-8")
            pins = {"skia": {"source": "https://skia.googlesource.com/skia.git", "pin": "a" * 40, "assets": [asset]}}
            resolver = ExternalResolver(root, None, pins)
            row = resolver.identify(str(gen / "build/include/SkCanvas.h"))
            self.assertEqual(row["path"], "@external/skia/" + "a" * 40 + "/build/include/SkCanvas.h")
            self.assertEqual(row["asset_sha256"], asset)
            (gen / "build/include/SkCanvas.h").write_text("tampered\n", encoding="utf-8")
            self.assertEqual(ExternalResolver(root, None, pins).identify(str(gen / "build/include/SkCanvas.h"))["pin"], "unresolved")
            (gen / ".skia-generation-manifest.json").unlink()
            self.assertEqual(ExternalResolver(root, None, pins).identify(str(gen / "build/include/SkCanvas.h"))["pin"], "unresolved")


class SystemIdentityTests(unittest.TestCase):
    """System and SDK paths are identified by their owner, never by name lookup."""

    DPKG = {"/usr/include/freetype2": ("libfreetype-dev", "2.13.2+dfsg-1ubuntu0.2"),
            "/usr/include/freetype2/ft2build.h": ("libfreetype-dev", "2.13.2+dfsg-1ubuntu0.2"),
            "/usr/include/libpng16": ("libpng-dev", "1.6.43-5build1")}
    PROBE = {"exists": lambda path: True, "dpkg": DPKG.get, "rpm": lambda path: None,
             "pkg-config": lambda path, module: None}

    def resolver(self, **changes):
        return ExternalResolver(REPO_ROOT, None, {}, system_probe=self.PROBE | changes)

    def test_linux_dpkg_owned_include_dirs(self):
        resolver = self.resolver()
        self.assertEqual(resolver.portable("/usr/include/freetype2"), "@system/libfreetype-dev/2.13.2+dfsg-1ubuntu0.2/freetype2")
        self.assertEqual(resolver.portable("/usr/include/libpng16"), "@system/libpng-dev/1.6.43-5build1/libpng16")

    def test_dpkg_and_pkg_config_agree_on_one_identity(self):
        pkg_config = {"pkg-config": lambda path, module: ("freetype2", "26.1.20")}
        with_both = self.resolver(**pkg_config).portable("/usr/include/freetype2")
        dpkg_only = self.resolver().portable("/usr/include/freetype2")
        self.assertEqual(with_both, dpkg_only)
        pkg_config_only = self.resolver(dpkg=lambda path: None, **pkg_config).identify("/usr/include/freetype2/ft2build.h")
        self.assertEqual(pkg_config_only["provider"], "pkg-config")

    def test_unowned_path_has_no_identity(self):
        resolver = self.resolver(dpkg=lambda path: None)
        self.assertTrue(receipt_path_violations({"public_include_dirs": [resolver.portable("/usr/include/freetype2")]}))

    def test_nonexistent_path_has_no_identity(self):
        owns_everything = {"dpkg": lambda path: ("libowner", "1.0"), "rpm": lambda path: None, "pkg-config": lambda path, module: None}
        resolver = ExternalResolver(REPO_ROOT, None, {}, system_probe=owns_everything)
        self.assertTrue(resolver.identify("/usr/include/g2b-no-such-dir/x.h", digest=False)["pin"] != "1.0")
        row = resolver.identify("/usr/include/g2b-no-such-dir/x.h")
        self.assertEqual(row["pin"], "unresolved")

    @unittest.skipUnless(__import__("shutil").which("pkg-config"), "pkg-config is not installed")
    def test_pkg_config_path_spoof_is_ignored(self):
        from vellum_closure import _pkg_config_owner
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            (root / "include").mkdir()
            (root / "include/spoof.h").write_text("", encoding="utf-8")
            (root / "g2bspoof.pc").write_text(
                f"Name: g2bspoof\nDescription: spoof\nVersion: 99.0.0\nCflags: -I{root}/include\n", encoding="utf-8")
            env = {**__import__("os").environ, "PKG_CONFIG_PATH": str(root)}
            with unittest.mock.patch.dict("os.environ", env):
                control = subprocess.run(["pkg-config", "--modversion", "g2bspoof"], capture_output=True, text=True, encoding="utf-8")
                self.assertEqual(control.stdout.strip(), "99.0.0")
                self.assertIsNone(_pkg_config_owner(str(root / "include/spoof.h"), "g2bspoof"))

    def test_sdk_row_carries_a_content_digest(self):
        with tempfile.TemporaryDirectory() as td:
            header = Path(td).resolve() / "SDKs/MacOSX15.0.sdk/usr/include/x.h"
            header.parent.mkdir(parents=True)
            header.write_text("sdk\n", encoding="utf-8")
            row = ExternalResolver(REPO_ROOT, None, {}).identify(str(header))
            self.assertEqual(row["path"], "@system/macosx-sdk/15.0/usr/include/x.h")
            self.assertEqual(row["sha256"], __import__("hashlib").sha256(b"sdk\n").hexdigest())
            self.assertEqual(external_input_violations({"source_root": str(REPO_ROOT), "external_inputs": [row]}), [])

    def test_windows_sdk_and_msvc_include_dirs(self):
        resolver = self.resolver()
        self.assertEqual(resolver.portable("C:/Program Files (x86)/Windows Kits/10/Include/10.0.22621.0/ucrt"),
                         "@system/windows-sdk/10.0.22621.0/ucrt")
        self.assertEqual(resolver.portable(r"C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Tools\MSVC\14.40.33807\include"),
                         "@system/msvc/14.40.33807/include")

    def test_linux_shaped_closure_passes_the_gate(self):
        resolver = self.resolver()
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            manifest = root / "manifest.json"
            dirs = [resolver.portable(p) for p in ("/usr/include/freetype2", "/usr/include/libpng16")]
            manifest.write_text(json.dumps({
                "schema": "pulp.vellum.closure.v1", "source_root": str(root), "files": [], "external_inputs": [],
                "public_include_dirs": dirs, "targets": [{"name": "pulp-canvas", "link_targets": [], "include_dirs": dirs}],
            }), encoding="utf-8")
            rc, out = run_gate(manifest)
            self.assertEqual(rc, 0, out)


def gpu_configure(gpu=True, skia=True, text_shaping=True, system="Darwin", processor="arm64", gpu_runtime=True):
    from vellum_closure import configure_options_sha256
    options = {"CMAKE_BUILD_TYPE": "Release", "PULP_ENABLE_GPU": "ON" if gpu else "OFF",
               "PULP_HAS_SKIA": "TRUE" if skia else "FALSE", "PULP_TEXT_SHAPING": "ON" if text_shaping else "OFF",
               "PULP_USE_GPU_RUNTIME": "ON" if gpu_runtime else "OFF",
               "CMAKE_SYSTEM_NAME": system, "CMAKE_SYSTEM_PROCESSOR": processor}
    return {"options": options, "options_sha256": configure_options_sha256(options),
            "identity": {"gpu": gpu, "skia": skia, "text_shaping": text_shaping, "build_type": "Release",
                         "system": system, "processor": processor}}


def skia_link(skia, **changes):
    """A Skia link input with the archive the generation receipt names."""
    link = {"dependency": "skia", "source": skia["source"], "pin": skia["pin"], "asset_sha256": skia["assets"][0],
            "archive": {"path": f"@external/skia/{skia['pin']}/build/linux-x64-gpu/lib/Release/libskia.a",
                        "sha256": "b" * 64}}
    return link | changes


def skia_input(skia):
    """The receipt-verified external input row that a Skia link input's archive must match."""
    link = skia_link(skia)
    return {"path": link["archive"]["path"], "source": skia["source"], "pin": skia["pin"],
            "asset_sha256": link["asset_sha256"], "sha256": link["archive"]["sha256"]}


def canvas_manifest(configure):
    from vellum_closure import fetchcontent_pins
    defines = (["PULP_HAS_SKIA=1"] if configure["identity"]["skia"] else []) + \
              (["PULP_HAS_TEXT_SHAPING=1"] if configure["identity"]["text_shaping"] else [])
    skia = fetchcontent_pins(REPO_ROOT)["skia"]
    links = [skia_link(skia)] \
        if configure["identity"]["skia"] else []
    return {"source_root": str(REPO_ROOT), "build_dir": None, "files": [],
            "external_inputs": [skia_input(skia)] if configure["identity"]["skia"] else [],
            "targets": [{"name": "pulp-canvas", "link_targets": ["pulp-platform"], "compile_definitions": defines,
                         "external_link_inputs": links}],
            "transitive_link_targets": ["pulp-platform"], "generated_inputs": [], "configure": configure}


class ExportProvenanceTests(unittest.TestCase):
    def test_export_refuses_a_closure_that_fails_provenance(self):
        from vellum_closure import exportable_closure, fetchcontent_pins
        sdl3 = fetchcontent_pins(REPO_ROOT)["sdl3"]
        good = {"source_root": str(REPO_ROOT), "build_dir": None, "configure": gpu_configure(), "external_inputs": [
            {"path": f"@external/sdl3/{sdl3['pin']}/include/SDL3/SDL.h", "source": sdl3["source"], "pin": sdl3["pin"], "sha256": "a" * 64}]}
        closure = exportable_closure(good, "unit")
        self.assertIsNone(closure["source_root"])
        forged = {**good, "external_inputs": [{**good["external_inputs"][0], "path": "@external/sdl3/" + "0" * 40 + "/SDL.h", "pin": "0" * 40}]}
        with self.assertRaises(SystemExit):
            exportable_closure(forged, "unit")
        with self.assertRaises(SystemExit):
            exportable_closure({**good, "public_include_dirs": ["/usr/include/freetype2"]}, "unit")

    def test_export_refuses_a_closure_without_its_configure(self):
        from vellum_closure import exportable_closure
        manifest = canvas_manifest(gpu_configure())
        exportable_closure(manifest, "canvas")
        with self.assertRaises(SystemExit):
            exportable_closure({k: v for k, v in manifest.items() if k != "configure"}, "canvas")

    def test_export_refuses_a_patch_replayed_onto_a_modified_base(self):
        from vellum_closure import exportable_closure
        manifest = {**canvas_manifest(gpu_configure()), "external_inputs": [
            {"path": "@external/choc/x", "patched": True, "base_modification": "e" * 64}]}
        with self.assertRaises(SystemExit) as raised:
            exportable_closure(manifest, "canvas")
        self.assertIn("modified base checkout", str(raised.exception))

    def test_canvas_closure_from_cpu_only_configure_is_refused(self):
        from vellum_closure import exportable_closure
        cpu = canvas_manifest(gpu_configure(gpu=False, skia=False, text_shaping=False))
        with self.assertRaises(SystemExit):
            exportable_closure(cpu, "canvas")
        labelled = exportable_closure(cpu, "canvas", cpu_only_units=["canvas"])
        self.assertEqual(labelled["configure"]["label"], "cpu-only")
        self.assertNotIn("label", exportable_closure(canvas_manifest(gpu_configure()), "canvas")["configure"])


class ConfigureRecordTests(unittest.TestCase):
    def test_external_view_prelude_directory_is_rejected_for_export(self):
        from vellum_closure import configure_options_sha256, configure_violations, exportable_closure
        configure = gpu_configure()
        configure["options"] = {**configure["options"], "PULP_VIEW_JS_DIR": "@external-path"}
        configure["options_sha256"] = configure_options_sha256(configure["options"])
        manifest = {**canvas_manifest(configure), "targets": [{"name": "pulp-view-script"}]}
        self.assertTrue(any("PULP_VIEW_JS_DIR" in violation for violation in configure_violations(manifest)))
        with self.assertRaisesRegex(SystemExit, "PULP_VIEW_JS_DIR"):
            exportable_closure(manifest, "view")

    def test_record_normalizes_the_default_view_prelude_directory(self):
        from vellum_closure import configure_record
        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            (build / "CMakeCache.txt").write_text(
                f"CMAKE_HOME_DIRECTORY:INTERNAL={REPO_ROOT}\n"
                f"PULP_VIEW_JS_DIR:PATH={REPO_ROOT / 'core/view/js'}\n", encoding="utf-8")
            record = configure_record(build)
        self.assertEqual(record["options"]["PULP_VIEW_JS_DIR"], "core/view/js")

    def test_record_captures_an_untyped_external_view_prelude_override(self):
        from vellum_closure import configure_record
        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            (build / "CMakeCache.txt").write_text(
                "CMAKE_HOME_DIRECTORY:INTERNAL=/repo\n"
                "PULP_VIEW_JS_DIR:UNINITIALIZED=/tmp/vellum-js\n", encoding="utf-8")
            record = configure_record(build)
        self.assertEqual(record["options"]["PULP_VIEW_JS_DIR"], "@host-path")

    def test_record_carries_options_and_identity_without_host_paths(self):
        from vellum_closure import configure_record
        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            (build / "CMakeCache.txt").write_text(
                "CMAKE_BUILD_TYPE:STRING=Release\nPULP_ENABLE_GPU:BOOL=ON\nPULP_TEXT_SHAPING:BOOL=ON\n"
                "PULP_HAS_SKIA:INTERNAL=TRUE\nPULP_SHARED_DIR:STRING=/Users/agent/cache\nPULP_SOURCE:PATH=/Users/agent/pulp\n"
                "OTHER_OPTION:BOOL=ON\n", encoding="utf-8")
            (build / "CMakeFiles/4.0").mkdir(parents=True)
            (build / "CMakeFiles/4.0/CMakeSystem.cmake").write_text(
                'set(CMAKE_SYSTEM_NAME "Linux")\nset(CMAKE_SYSTEM_PROCESSOR "x86_64")\n', encoding="utf-8")
            record = configure_record(build)
        self.assertEqual(record["identity"], {"gpu": True, "skia": True, "text_shaping": True, "build_type": "Release",
                                              "system": "Linux", "processor": "x86_64"})
        self.assertEqual(record["options"]["PULP_SHARED_DIR"], "@host-path")
        self.assertEqual((record["options"]["CMAKE_SYSTEM_NAME"], record["options"]["CMAKE_SYSTEM_PROCESSOR"]), ("Linux", "x86_64"))
        self.assertNotIn("PULP_SOURCE", record["options"])
        self.assertNotIn("OTHER_OPTION", record["options"])
        self.assertEqual(receipt_path_violations({"configure": record}), [])

    def test_ios_record_derives_only_an_unspecified_arm64_processor(self):
        from vellum_closure import configure_options_sha256, configure_record
        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            system = build / "CMakeFiles/4.4.3/CMakeSystem.cmake"
            system.parent.mkdir(parents=True)
            for arch, processor, expected in [
                ("arm64", None, "arm64"),
                ("arm64", "", "arm64"),
                ("arm64", "x86_64", "x86_64"),
                ("arm64;x86_64", "", ""),
                ("x86_64", "", ""),
                ("", "", ""),
            ]:
                with self.subTest(arch=arch, processor=processor):
                    (build / "CMakeCache.txt").write_text(
                        "CMAKE_GENERATOR:INTERNAL=Ninja\n"
                        "CMAKE_OSX_SYSROOT:STRING=iphonesimulator\n"
                        f"CMAKE_OSX_ARCHITECTURES:STRING={arch}\n", encoding="utf-8")
                    content = 'set(CMAKE_SYSTEM_NAME "iOS")\n'
                    if processor is not None:
                        content += f'set(CMAKE_SYSTEM_PROCESSOR "{processor}")\n'
                    system.write_text(content, encoding="utf-8")
                    record = configure_record(build)
                    self.assertEqual(record["identity"]["processor"], expected)
                    self.assertEqual(record["options"].get("CMAKE_SYSTEM_PROCESSOR", ""), expected)
                    self.assertEqual(record["options"]["CMAKE_OSX_ARCHITECTURES"], arch)
                    self.assertEqual(record["options_sha256"], configure_options_sha256(record["options"]))

    def test_build_type_must_agree_with_options_and_codemodel(self):
        from vellum_closure import configure_violations, configure_options_sha256
        manifest = {**canvas_manifest(gpu_configure()), "configuration": "Release"}
        self.assertEqual(configure_violations(manifest), [])
        self.assertTrue(configure_violations({**manifest, "configuration": "Debug"}))
        debug = gpu_configure()
        debug["options"]["CMAKE_BUILD_TYPE"] = "Debug"
        debug["options_sha256"] = configure_options_sha256(debug["options"])
        self.assertTrue(any("CMAKE_BUILD_TYPE" in v for v in configure_violations({**manifest, "configure": debug})))
        claimed = gpu_configure()
        claimed["identity"] = {**claimed["identity"], "system": "Linux", "processor": "x86_64"}
        found = configure_violations({**manifest, "configure": claimed})
        self.assertTrue(any("CMAKE_SYSTEM_NAME" in v for v in found) and any("CMAKE_SYSTEM_PROCESSOR" in v for v in found))

    def test_record_must_match_the_build_tree_it_names(self):
        from vellum_closure import configure_record, configure_violations
        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            (build / "CMakeCache.txt").write_text(
                "CMAKE_BUILD_TYPE:STRING=Release\nPULP_ENABLE_GPU:BOOL=ON\nPULP_TEXT_SHAPING:BOOL=ON\n"
                "PULP_HAS_SKIA:INTERNAL=TRUE\nCMAKE_OSX_SYSROOT:PATH=/opt/MacOSX.sdk\n"
                "CMAKE_OSX_ARCHITECTURES:STRING=arm64;x86_64\n", encoding="utf-8")
            (build / "CMakeFiles/4.0").mkdir(parents=True)
            (build / "CMakeFiles/4.0/CMakeSystem.cmake").write_text(
                'set(CMAKE_SYSTEM_NAME "Darwin")\nset(CMAKE_SYSTEM_PROCESSOR "arm64")\n', encoding="utf-8")
            record = configure_record(build)
            self.assertNotIn("CMAKE_OSX_SYSROOT", record["options"])
            self.assertNotIn("CMAKE_OSX_ARCHITECTURES", record["options"])
            manifest = {**canvas_manifest(record), "build_dir": str(build), "configuration": "Release"}
            self.assertEqual(configure_violations(manifest), [])
            claimed_linux = {**record, "identity": {**record["identity"], "system": "Linux"}}
            self.assertTrue(any("build tree" in v for v in configure_violations({**manifest, "configure": claimed_linux})))

    def test_record_must_agree_with_its_options_and_targets(self):
        from vellum_closure import configure_violations
        manifest = canvas_manifest(gpu_configure())
        self.assertEqual(configure_violations(manifest), [])
        tampered = gpu_configure()
        tampered["options"]["PULP_ENABLE_GPU"] = "OFF"
        self.assertTrue(configure_violations({**manifest, "configure": tampered}))
        cpu_defines = {**manifest, "targets": [{**manifest["targets"][0], "compile_definitions": []}]}
        self.assertTrue(any("Skia identity" in v for v in configure_violations(cpu_defines)))


class IosBuildTargetTests(unittest.TestCase):
    def test_compile_recipes_require_matching_architecture_and_sdk(self):
        for platform, sdk, sdk_path, opposite in (
            ("ios-device-arm64", "iphoneos", "/SDKs/iPhoneOS26.0.sdk", "iphonesimulator"),
            ("ios-simulator-arm64", "iphonesimulator", "/SDKs/iPhoneSimulator26.0.sdk", "iphoneos"),
        ):
            valid = f'-arch arm64 -isysroot "{sdk_path}"'
            for generator in ("Ninja", "Ninja Multi-Config", "Unix Makefiles"):
                for case, flags, accepted in (
                    ("split sysroot", valid, True),
                    ("include named triple", f"{valid} -I -triple", True),
                    ("include named sysroot", f"{valid} -I -isysroot", True),
                    ("malformed deployment", f"{valid} -miphoneos-version-min=16..0", False),
                    ("zero deployment", f"{valid} -miphoneos-version-min=0.0.0", False),
                    ("warning forwarding", f"{valid} -Wl,-arch,x86_64", False),
                    ("preprocessor forwarding", f"{valid} -Wp,@hidden.rsp", False),
                    ("assembler forwarding", f"{valid} -Wa,@hidden.rsp", False),
                    ("warning operand", f"{valid} -Werror=foo input.cpp", False),
                    ("Pulp AppleClang flags", f"{valid} {PULP_APPLE_FLAGS}", True),
                    ("device deployment", f"{valid} -miphoneos-version-min=16.0", sdk == "iphoneos"),
                    ("simulator deployment", f"{valid} -mios-simulator-version-min=16.0", sdk == "iphonesimulator"),
                    ("response include operand", f"-arch arm64 -I @hidden.rsp -isysroot{sdk_path}", False),
                    ("unsupported include separator", f"{valid} -I-", False),
                    ("joined sysroot", f'-arch arm64 -isysroot"{sdk_path}"', True),
                    ("normal CMake flags", f'{valid} -O3 -DNDEBUG -std=gnu++20 -fPIC '
                     '-fvisibility=hidden -Wall -Wextra -I "include path" -isystem vendor', True),
                    ("CMake Objective-C++ standard alias", f"{valid} -std=c++2a", True),
                    ("split standard alias", f"{valid} -std c++2a", False),
                    ("unsupported standard value", f"{valid} -std=c++2ax", False),
                    ("input after standard alias", f"{valid} -std=c++2a input.mm", False),
                    ("joined include and define", f'{valid} -Iinclude -DNDEBUG -UDEBUG', True),
                    ("SDK consumed as include", f"-arch arm64 -I -isysroot{sdk_path}", False),
                    ("split SDK consumed as include", f"-arch arm64 -I -isysroot {sdk_path}", False),
                    ("architecture consumed as include", f"-I -arch arm64 -isysroot {sdk_path}", False),
                    ("architecture consumed as define", f"-D -arch arm64 -isysroot {sdk_path}", False),
                    ("include operand resembles SDK", f"{valid} -I -isysroot/SDKs/MacOSX.sdk", True),
                    ("include operand resembles architecture", f"{valid} -I -arch", True),
                    ("unsupported joined architecture", f"-archarm64 -isysroot {sdk_path}", False),
                    ("PCH operand hides SDK", f"-arch arm64 -include-pch -isysroot{sdk_path}", False),
                    ("unknown option", f"{valid} -unknown-option", False),
                    ("forwarded option", f"{valid} -Xclang -triple", False),
                    ("response file", f"{valid} @flags.rsp", False),
                    ("missing include operand", f"{valid} -I", False),
                    ("malformed quoting", f'{valid} "', False),
                    ("missing SDK", "-arch arm64", False),
                    ("missing architecture", f"-isysroot {sdk_path}", False),
                    ("opposite SDK", f"-arch arm64 -isysroot {opposite}", False),
                    ("conflicting SDK", f"{valid} -isysroot {opposite}", False),
                    ("conflicting architecture", f"{valid} -arch x86_64", False),
                ):
                    with self.subTest(platform=platform, generator=generator, case=case):
                        self.check_recipe(platform, sdk, generator, valid, flags, accepted)

    def check_recipe(self, platform, sdk, generator, valid, flags, accepted):
        from vellum_closure import ios_build_violations

        targets = {"demo-id": {"name": "demo", "compileGroups": [
            {"compileCommandFragments": [{"fragment": recipe}]} for recipe in (valid, flags)
        ]}}
        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            sdk_name = "iPhoneOS26.0.sdk" if sdk == "iphoneos" else "iPhoneSimulator26.0.sdk"
            (build / "CMakeCache.txt").write_text(
                f"CMAKE_GENERATOR:INTERNAL={generator}\n"
                f"CMAKE_OSX_SYSROOT:STRING={build / sdk_name}\n"
                "CMAKE_OSX_ARCHITECTURES:STRING=arm64\n"
                "CMAKE_CXX_COMPILER:FILEPATH=/usr/bin/clang++\n", encoding="utf-8")
            sdk_path = make_sdk(build / sdk_name)
            for group in targets["demo-id"]["compileGroups"]:
                fragment = group["compileCommandFragments"][0]
                fragment["fragment"] = fragment["fragment"].replace("/SDKs/" + sdk_path.name, str(sdk_path))
            with unittest.mock.patch("vellum_closure.subprocess.run", side_effect=fixture_driver), \
                 unittest.mock.patch("vellum_closure.codemodel", return_value=({}, targets)):
                violations = ios_build_violations(platform, build, {"demo"})

        if accepted:
            self.assertEqual(violations, [])
        else:
            self.assertEqual(len(violations), 1, violations)

    def test_ninja_gate_checks_the_configured_compiler_and_requires_recipe_evidence(self):
        from vellum_closure import ios_build_violations, ios_driver_output

        def run(cache_extra, target_extra, compiler="/usr/bin/clang++", sysroot=None):
            with tempfile.TemporaryDirectory() as td:
                build = Path(td)
                sdk_path = make_sdk(build / "iPhoneSimulator26.0.sdk")
                if sysroot == "missing":
                    sysroot = str(build / "iPhoneSimulator99.0.sdk")
                elif sysroot == "hidden":
                    sysroot = str(make_sdk(build / "iPhoneSimulator23.0.sdk", canonical="macosx15.0"))
                (build / "CMakeCache.txt").write_text(
                    f"CMAKE_GENERATOR:INTERNAL=Ninja\nCMAKE_OSX_SYSROOT:STRING={sysroot or sdk_path}\n"
                    f"CMAKE_CXX_COMPILER:FILEPATH={compiler}\n{cache_extra}", encoding="utf-8")
                group = {"language": "CXX", "compileCommandFragments": [
                    {"fragment": f"-arch arm64 -isysroot {sdk_path} {PULP_APPLE_FLAGS}"}]}
                target = {"name": "demo", "sources": [{"path": "a.cpp", "compileGroupIndex": 0}],
                          "compileGroups": [group]} | target_extra
                ios_driver_output.cache_clear()
                with unittest.mock.patch("vellum_closure.subprocess.run", side_effect=fixture_driver) as driver, \
                     unittest.mock.patch("vellum_closure.codemodel", return_value=({}, {"demo-id": target})):
                    result = ios_build_violations("ios-simulator-arm64", build, {"demo"})
                    return result, [call.args[0][0] for call in driver.call_args_list]

        violations, drivers = run("", {})
        self.assertEqual(violations, [])
        self.assertEqual(drivers, ["/usr/bin/clang++"])  # the configured compiler is the one dry-run
        # A target with no compile recipe still cannot certify an unavailable or mislabelled SDK.
        for sysroot in ("missing", "hidden", "iphoneos", "iphonesimulator99.0"):
            with self.subTest(sysroot=sysroot):
                violations, _ = run("", {"sources": [], "compileGroups": []}, sysroot=sysroot)
                self.assertEqual(len(violations), 1, violations)
                self.assertIn("CMAKE_OSX_SYSROOT", violations[0])
        for label, cache, target, compiler in (
            ("wrapper compiler", "", {}, "/tmp/wrapper/clang++"),
            ("relative compiler", "", {}, "clang++"),
            ("not a clang driver", "", {}, "/usr/bin/gcc"),
            ("compiler launcher", "CMAKE_CXX_COMPILER_LAUNCHER:STRING=/tmp/ccache\n", {}, "/usr/bin/clang++"),
            ("no compile groups", "", {"compileGroups": []}, "/usr/bin/clang++"),
            ("compilable source without a recipe entry", "",
             {"sources": [{"path": "a.cpp", "compileGroupIndex": 0}, {"path": "b.mm"}]}, "/usr/bin/clang++"),
            ("source names a missing recipe", "", {"sources": [{"path": "a.cpp", "compileGroupIndex": 3}]},
             "/usr/bin/clang++"),
            ("unsupported language", "", {"compileGroups": [{"language": "Swift"}]}, "/usr/bin/clang++"),
        ):
            with self.subTest(label):
                violations, _ = run(cache, target, compiler)
                self.assertEqual(len(violations), 1, violations)

    def test_driver_requires_one_matching_frontend_and_caches_recipes(self):
        from vellum_closure import ios_target_flags_violation, ios_driver_output

        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        sdk_path = Path(temporary.name) / "iPhoneSimulator26.0.sdk"
        make_sdk(sdk_path)
        bare_sdk = sdk_path.parent / "iphonesimulator"
        make_sdk(bare_sdk)
        sdk_file = sdk_path.parent / "iPhoneSimulator25.0.sdk"
        sdk_file.touch()
        flags = f"-arch arm64 -isysroot {sdk_path}"
        frontend = ('"/trusted/clang" "-cc1" "-triple" "arm64-apple-ios16.0-simulator" '
                    '"-isysroot" "/SDKs/iPhoneSimulator26.0.sdk"')
        frontend = frontend.replace("/SDKs/iPhoneSimulator26.0.sdk", str(sdk_path))
        valid = "Apple clang version 17.0.0\n" + frontend
        for output, rc, accepted in (
            (valid, 0, True),
            (valid.replace(str(sdk_path), str(bare_sdk)), 0, False),
            (valid.replace(str(sdk_path), str(sdk_file)), 0, False),
            (valid.replace(str(sdk_path), sdk_path.name), 0, False),
            (valid + ' "-I" "-triple"', 0, True),
            (valid + ' "-I" "-isysroot"', 0, True),
            (valid.replace(str(sdk_path), str(sdk_path.parent / "missing/iPhoneSimulator26.0.sdk")), 0, False),
            (valid.replace("ios16.0", "ios0.0.0"), 0, False),
            (valid.replace("ios16.0", "ios16.0.0.1"), 0, False),
            (valid.replace("-simulator", ""), 0, False),
            (valid.replace("arm64-apple", "x86_64-apple"), 0, False),
            (valid.replace("iPhoneSimulator", "iPhoneOS"), 0, False),
            (valid + "\n" + frontend, 0, False),
            ("Apple clang version 17.0.0", 0, False),
            (valid.replace("Apple clang", "clang"), 0, False),
            (valid, 1, False),
        ):
            with self.subTest(output=output, rc=rc):
                ios_driver_output.cache_clear()
                result = subprocess.CompletedProcess([], rc, "", output)
                with unittest.mock.patch("vellum_closure.subprocess.run", return_value=result) as probe:
                    for _ in range(2):
                        self.assertEqual(ios_target_flags_violation(
                            flags, "iphonesimulator", require_arch=True), not accepted)
                    self.assertEqual(probe.call_count, 1)
                    command = probe.call_args.args[0]
                    self.assertEqual(command[:2], ["/usr/bin/clang++", "-###"])
                    self.assertEqual(command[-4:], ["-x", "c++", "-c", "/dev/null"])
                    self.assertEqual(probe.call_args.kwargs["timeout"], 10)
        for failure in (OSError("unavailable"), subprocess.TimeoutExpired("clang++", 10)):
            ios_driver_output.cache_clear()
            with unittest.mock.patch("vellum_closure.subprocess.run", side_effect=failure):
                self.assertTrue(ios_target_flags_violation(flags, "iphonesimulator", require_arch=True))
        ios_driver_output.cache_clear()

    @unittest.skipUnless(shutil.which("xcrun"), "actual Apple Clang requires Xcode")
    def test_actual_apple_clang_recipes(self):
        from vellum_closure import ios_target_flags_violation, ios_driver_output

        for sdk in ("iphoneos", "iphonesimulator"):
            result = subprocess.run(["xcrun", "--sdk", sdk, "--show-sdk-path"],
                                    capture_output=True, text=True, encoding="utf-8", timeout=10)
            if result.returncode:
                self.skipTest(f"{sdk} SDK unavailable")
            flags = f"-arch arm64 -isysroot {shlex.quote(result.stdout.strip())} {PULP_APPLE_FLAGS}"
            for extra in ("", " -I -triple", " -I -isysroot"):
                with self.subTest(sdk=sdk, extra=extra):
                    ios_driver_output.cache_clear()
                    self.assertFalse(ios_target_flags_violation(flags + extra, sdk, require_arch=True))
            for extra in (" -target x86_64-apple-ios16.0-simulator", " @hidden.rsp",
                          " -miphoneos-version-min=0.0.0", " -miphoneos-version-min=16..0"):
                self.assertTrue(ios_target_flags_violation(flags + extra, sdk, require_arch=True))
            missing = Path(tempfile.gettempdir()) / "absent-closure-sdk" / Path(result.stdout.strip()).name
            self.assertFalse(missing.exists())
            self.assertTrue(ios_target_flags_violation(
                f"-arch arm64 -isysroot {shlex.quote(str(missing))}", sdk, require_arch=True))

    def test_cached_driver_output_rechecks_sdk_directory(self):
        from vellum_closure import ios_target_flags_violation, ios_driver_output

        with tempfile.TemporaryDirectory(prefix="simulator-fixture-") as td:
            sdk = Path(td) / "iPhoneOS26.0.sdk"
            make_sdk(sdk)
            flags = f"-arch arm64 -isysroot {sdk}"
            ios_driver_output.cache_clear()
            with unittest.mock.patch("vellum_closure.subprocess.run", side_effect=fixture_driver) as probe:
                self.assertFalse(ios_target_flags_violation(flags, "iphoneos", require_arch=True))
                (sdk / "SDKSettings.json").unlink()
                sdk.rmdir()
                self.assertTrue(ios_target_flags_violation(flags, "iphoneos", require_arch=True))
                self.assertEqual(probe.call_count, 1)

    def test_xcode_sdkroot_requires_matching_identifier_or_directory(self):
        from vellum_closure import ios_xcode_violations

        project = {"rootObject": "project", "objects": {
            "project": {"targets": ["demo"], "buildConfigurationList": "project-configs"},
            "demo": {"name": "demo", "buildConfigurationList": "demo-configs"},
            "project-configs": {"buildConfigurations": ["project-release"]},
            "demo-configs": {"buildConfigurations": ["demo-release"]},
            "project-release": {"name": "Release", "buildSettings": {}},
            "demo-release": {"name": "Release", "buildSettings": {}},
        }}
        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            pbxproj = build / "Demo.xcodeproj/project.pbxproj"
            pbxproj.parent.mkdir()
            pbxproj.touch()
            other_directory = make_sdk(build / "MacOSX.sdk")
            for sdk, basename in (("iphonesimulator", "iPhoneSimulator"), ("iphoneos", "iPhoneOS")):
                directory = make_sdk(build / f"{basename}26.0.sdk")
                alias = build / f"{basename}.sdk"
                alias.symlink_to(directory, target_is_directory=True)
                wrong_alias = build / f"{basename}24.0.sdk"
                wrong_alias.symlink_to(other_directory, target_is_directory=True)
                # The name says this family; the SDK's own settings say it is the macOS SDK.
                hidden = make_sdk(build / f"{basename}23.0.sdk", canonical="macosx15.0")
                file = build / f"{basename}25.0.sdk"
                file.touch()
                missing = build / f"{basename}0.1.sdk"

                def xcrun(command, **kwargs):
                    available = {sdk: directory, f"{sdk}26.0": directory, f"{sdk}23.0": hidden}
                    path = available.get(command[2])
                    return subprocess.CompletedProcess(command, 0 if path else 1, str(path or ""), "")

                for scope in ("project", "demo"):
                    project_settings = project["objects"]["project-release"]["buildSettings"]
                    project_settings.update(ARCHS="arm64", SDKROOT=sdk)
                    project["objects"]["demo-release"]["buildSettings"].clear()
                    settings = project["objects"][f"{scope}-release"]["buildSettings"]
                    for value, accepted in ((sdk, True), (f"{sdk}26.0", True), (str(directory), True), (str(alias), True),
                                            (f"{sdk}99.0", False),  # no such SDK is installed
                                            (f"{sdk}23.0", False),  # resolves to a directory that is not this family's SDK
                                            (str(hidden), False),
                                            (str(missing), False), (str(file), False),
                                            (str(wrong_alias), False), (f"SDKs/{basename}26.0.sdk", False)):
                        settings["SDKROOT"] = value
                        with self.subTest(sdk=sdk, scope=scope, value=value), \
                             unittest.mock.patch.dict(os.environ, {"XCODE_XCCONFIG_FILE": ""}), \
                             unittest.mock.patch("vellum_closure.subprocess.run", side_effect=xcrun), \
                             unittest.mock.patch("vellum_closure.subprocess.check_output",
                                                 return_value=json.dumps(project)):
                            violations = ios_xcode_violations(build, sdk, {"demo"})
                            expected = [] if accepted else [
                                f"{scope}: Xcode SDKROOT={value!r} conflicts with the arm64 {sdk} target"]
                            self.assertEqual(violations, expected)

    def test_xcode_target_inherits_project_architecture_and_sdk(self):
        from vellum_closure import ios_build_violations

        project = {"rootObject": "project", "objects": {
            "project": {"targets": ["demo"], "buildConfigurationList": "project-configs"},
            "demo": {"name": "demo", "buildConfigurationList": "demo-configs", "buildPhases": ["sources"]},
            "sources": {"isa": "PBXSourcesBuildPhase", "files": ["source"]},
            "source": {"isa": "PBXBuildFile", "settings": {
                "COMPILER_FLAGS": "$(inherited) -ffp-contract=on"}},
            "unselected-source": {"isa": "PBXBuildFile", "settings": {"COMPILER_FLAGS": "-arch x86_64"}},
            "project-configs": {"buildConfigurations": ["project-release"]},
            "demo-configs": {"buildConfigurations": ["demo-release"]},
            "project-release": {"name": "Release", "buildSettings": {
                "ARCHS": "arm64", "SDKROOT": "iphonesimulator",
            }},
            "demo-release": {"name": "Release", "buildSettings": {"OTHER_CFLAGS": ["$(inherited)"]}},
        }}
        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            (build / "CMakeCache.txt").write_text("CMAKE_GENERATOR:INTERNAL=Xcode\n", encoding="utf-8")
            pbxproj = build / "Demo.xcodeproj/project.pbxproj"
            pbxproj.parent.mkdir()
            pbxproj.touch()
            # SDKROOT=iphonesimulator is resolved through xcrun; a fixture SDK keeps the
            # result independent of whether the host has Xcode.
            sdk_directory = make_sdk(build / "iPhoneSimulator26.0.sdk")

            def xcrun(command, **kwargs):
                found = command[:2] == ["xcrun", "--sdk"] and command[2] == "iphonesimulator"
                return subprocess.CompletedProcess(command, 0 if found else 1,
                                                   str(sdk_directory) if found else "", "")

            with unittest.mock.patch.dict(os.environ, {"XCODE_XCCONFIG_FILE": ""}), \
                 unittest.mock.patch("vellum_closure.subprocess.run", side_effect=xcrun), \
                 unittest.mock.patch("vellum_closure.subprocess.check_output", return_value=json.dumps(project)):
                self.assertEqual(ios_build_violations("ios-simulator-arm64", build, {"demo"}), [])
                project["objects"]["source"]["settings"]["COMPILER_FLAGS"] = PULP_APPLE_FLAGS
                with self.subTest(source_flags=PULP_APPLE_FLAGS), unittest.mock.patch(
                        "vellum_closure.subprocess.check_output", return_value=json.dumps(project)):
                    self.assertEqual(ios_build_violations("ios-simulator-arm64", build, {"demo"}), [])
                project["objects"]["source"]["settings"]["COMPILER_FLAGS"] = "$(inherited)"
                for version in ("16..0", ".", "0.0.0", "16.0.0.1", "$(UNRESOLVED)"):
                    project["objects"]["demo-release"]["buildSettings"]["IPHONEOS_DEPLOYMENT_TARGET"] = version
                    with self.subTest(deployment=version), unittest.mock.patch(
                            "vellum_closure.subprocess.check_output", return_value=json.dumps(project)):
                        self.assertTrue(ios_build_violations("ios-simulator-arm64", build, {"demo"}))

                project["objects"]["demo-release"]["buildSettings"]["IPHONEOS_DEPLOYMENT_TARGET"] = "16.0"
                with unittest.mock.patch("vellum_closure.subprocess.check_output",
                                         return_value=json.dumps(project)) as reader:
                    self.assertEqual(ios_build_violations("ios-simulator-arm64", build, {"demo"}), [])
                    self.assertEqual(reader.call_args.kwargs.get("timeout"), 10)
                for flags in ("-arch x86_64", "-miphoneos-version-min=16.0",
                              "-I @hidden.rsp", "-I-"):
                    with self.subTest(source_flags=flags):
                        project["objects"]["source"]["settings"]["COMPILER_FLAGS"] = flags
                        with unittest.mock.patch("vellum_closure.subprocess.check_output",
                                                 return_value=json.dumps(project)):
                            self.assertTrue(ios_build_violations("ios-simulator-arm64", build, {"demo"}))



class AndroidPlatformClosureTests(unittest.TestCase):
    def manifest(self, *, abi="arm64-v8a", toolchain=True, archive_dir="android-gpu", target="pulp-canvas"):
        toolchain_file = "/opt/android-sdk/ndk/30.0.14904198/build/cmake/android.toolchain.cmake" if toolchain else ""
        return {
            "configure": {
                "options": {"CMAKE_SYSTEM_NAME": "Android", "CMAKE_TOOLCHAIN_FILE": toolchain_file,
                            "ANDROID_ABI": abi, "ANDROID_PLATFORM": "android-26",
                            "CMAKE_ANDROID_NDK_VERSION": "30.0.14904198"},
                "identity": {"system": "Android", "gpu": True, "skia": True},
            },
            "targets": [{"name": target, "external_link_inputs": [{
                "dependency": "skia", "archive": {"path": f"@external/skia/{'a' * 40}/build/{archive_dir}/lib/Release/libskia.a"},
            }]}],
        }

    def test_android_export_accepts_matching_toolchain_abi_and_archive(self):
        from vellum_closure import android_platform_violations
        self.assertEqual(android_platform_violations("android-arm64-v8a", self.manifest()), [])
        self.assertEqual(android_platform_violations(
            "android-x86_64", self.manifest(abi="x86_64", archive_dir="android-gpu-x86_64")), [])

    def test_android_export_refuses_wrong_abi(self):
        from vellum_closure import android_platform_violations
        self.assertTrue(android_platform_violations("android-arm64-v8a", self.manifest(abi="x86_64")))

    def test_android_export_refuses_host_configure_without_ndk_toolchain(self):
        from vellum_closure import android_platform_violations
        self.assertTrue(android_platform_violations("android-arm64-v8a", self.manifest(toolchain=False)))

    def test_android_export_accepts_foundation_without_skia(self):
        from vellum_closure import android_platform_violations
        manifest = self.manifest(target="pulp-foundation")
        del manifest["targets"][0]["external_link_inputs"]
        self.assertEqual(android_platform_violations("android-arm64-v8a", manifest), [])

    def test_android_export_refuses_canvas_without_skia(self):
        from vellum_closure import android_platform_violations
        manifest = self.manifest()
        del manifest["targets"][0]["external_link_inputs"]
        self.assertEqual(android_platform_violations("android-arm64-v8a", manifest),
                         ["Android closure records no Skia link input"])

    def test_android_export_refuses_wrong_skia_archive(self):
        from vellum_closure import android_platform_violations
        for target in ("pulp-canvas", "pulp-render-2d"):
            with self.subTest(target=target):
                manifest = self.manifest(target=target, archive_dir="linux-gpu")
                self.assertEqual(android_platform_violations("android-arm64-v8a", manifest),
                                 ["Android Skia link input does not use the android-gpu archive"])

    def test_android_configure_record_reads_ndk_revision_from_toolchain(self):
        from vellum_closure import android_platform_violations, configure_record
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            build = root / "build"
            build.mkdir()
            ndk = root / "android-sdk/ndk/30.0.14904198"
            toolchain = ndk / "build/cmake/android.toolchain.cmake"
            toolchain.parent.mkdir(parents=True)
            toolchain.touch()
            cache = build / "CMakeCache.txt"
            cache_entries = (
                f"CMAKE_TOOLCHAIN_FILE:FILEPATH={toolchain}\n"
                "ANDROID_ABI:STRING=arm64-v8a\nANDROID_PLATFORM:STRING=android-26\n")
            cache.write_text(cache_entries, encoding="utf-8")
            system = build / "CMakeFiles/fixture/CMakeSystem.cmake"
            system.parent.mkdir(parents=True)
            system.write_text('set(CMAKE_SYSTEM_NAME "Android")\nset(CMAKE_SYSTEM_PROCESSOR "aarch64")\n',
                              encoding="utf-8")
            manifest = self.manifest()
            properties = ndk / "source.properties"
            properties.write_text("Pkg.Desc = Android NDK\nPkg.Revision = 30.0.14904198\n", encoding="utf-8")
            record = configure_record(build)
            manifest["configure"] = record
            self.assertEqual(record["options"]["CMAKE_TOOLCHAIN_FILE"], "android.toolchain.cmake")
            self.assertEqual(record["options"].get("CMAKE_ANDROID_NDK_VERSION"), "30.0.14904198")
            self.assertEqual(android_platform_violations("android-arm64-v8a", manifest), [])

            override = root / "custom-ndk"
            override.mkdir()
            (override / "source.properties").write_text("Pkg.Revision = 29.0.14206865\n", encoding="utf-8")
            cache.write_text(cache_entries + f"ANDROID_NDK:PATH={override}\n", encoding="utf-8")
            manifest["configure"] = configure_record(build)
            self.assertEqual(manifest["configure"]["options"].get("CMAKE_ANDROID_NDK_VERSION"), "29.0.14206865")
            self.assertEqual(android_platform_violations("android-arm64-v8a", manifest),
                             ["Android closure requires NDK 30.0.14904198"])

            cache.write_text(cache_entries + "CMAKE_ANDROID_NDK_VERSION:STRING=30.0.14904198\n", encoding="utf-8")
            for contents, revision in (
                    ("Pkg.Revision = 29.0.14206865\n", "29.0.14206865"),
                    ("Pkg.Revision = invalid\n", None),
                    ("Pkg.Revision = 29.0.14206865-beta1\n", "29.0.14206865"),
                    ("Pkg.Revision = 30.0.14904198-preview\n", None),
                    ("Pkg.Revision = 30.0.14904198\nPkg.Revision = 29.0.14206865\n", None),
                    (None, None)):
                with self.subTest(contents=contents):
                    if contents is None:
                        properties.unlink()
                    else:
                        properties.write_text(contents, encoding="utf-8")
                    record = configure_record(build)
                    manifest["configure"] = record
                    self.assertEqual(record["options"].get("CMAKE_ANDROID_NDK_VERSION"), revision)
                    self.assertEqual(android_platform_violations("android-arm64-v8a", manifest),
                                     ["Android closure requires NDK 30.0.14904198"])


    def test_preview_ndk_revision_records_its_base_version(self):
        from vellum_closure import android_ndk_revision

        with tempfile.TemporaryDirectory() as td:
            ndk = Path(td) / "ndk"
            ndk.mkdir()
            (ndk / "source.properties").write_text("Pkg.Desc = Android NDK\nPkg.Revision = 30.0.14904198-beta1\n",
                                                  encoding="utf-8")
            self.assertEqual(android_ndk_revision(ndk), "30.0.14904198")
            (ndk / "source.properties").write_text("Pkg.Revision = 30.0.14904198-beta1x\n", encoding="utf-8")
            self.assertIsNone(android_ndk_revision(ndk))


class ProducerAttributionTests(unittest.TestCase):
    SDL_REVISION = "@build/_deps/sdl3-build/include-revision/SDL3/SDL_revision.h"

    def gate(self, files, generated):
        with tempfile.TemporaryDirectory() as td:
            manifest = Path(td) / "manifest.json"
            manifest.write_text(json.dumps({"schema": "pulp.vellum.closure.v1", "source_root": str(REPO_ROOT), "files": files, "targets": [],
                                            "external_inputs": [], "generated_inputs": generated}),
                                encoding="utf-8")
            return run_gate(manifest)

    def test_planted_audio_edge_via_misattributed_producer_fails(self):
        rc, out = self.gate(["tools/cmake/PulpInstallRules.cmake"], [
            {"path": self.SDL_REVISION, "sha256": "a" * 64, "producer_paths": ["tools/cmake/PulpInstallRules.cmake"]}])
        self.assertEqual(rc, 1)
        self.assertIn("forbidden target reference tools/cmake/PulpInstallRules.cmake", out)
        self.assertIn(f"generated input attributed to a non-producer {self.SDL_REVISION}", out)

    def test_generated_input_must_name_its_real_generator(self):
        rc, out = self.gate(["core/view/cmake/PulpViewJsPreludes.cmake"], [
            {"path": "@build/core/runtime/generated/Release/pulp/runtime/build_info.hpp", "sha256": "a" * 64,
             "producer_paths": ["core/view/cmake/PulpViewJsPreludes.cmake"]}])
        self.assertEqual(rc, 1)
        self.assertIn("attributed to a non-producer", out)

    def test_producer_without_its_generated_output_fails(self):
        rc, out = self.gate(["core/view/cmake/PulpViewJsPreludes.cmake", "core/view/js/embed_js.py"], [])
        self.assertEqual(rc, 1)
        self.assertIn("producer in closure without its generated input core/view/cmake/PulpViewJsPreludes.cmake", out)

    def test_registry_names_real_generators(self):
        from vellum_closure import generated_producers, generated_dependency
        self.assertIsNone(generated_producers(self.SDL_REVISION, REPO_ROOT))
        self.assertEqual(generated_dependency(self.SDL_REVISION, ExternalResolver(REPO_ROOT, None))["name"], "sdl3")
        fonts = generated_producers("@build/core/canvas/pulp-bundled-fonts_data.hpp", REPO_ROOT)
        self.assertIn("tools/cmake/PulpEmbedData.cmake", fonts)
        self.assertIn("external/fonts/Inter-Regular.ttf", fonts)
        self.assertNotIn("core/canvas/src/bundled_fonts.cpp", fonts)
        per_font = generated_producers("@build/core/canvas/pulp-bundled-fonts_data_Inter_Regular_ttf.cpp", REPO_ROOT)
        self.assertEqual(per_font, fonts)
        emoji = generated_producers("@build/core/canvas/pulp-bundled-noto-color-emoji_data.hpp", REPO_ROOT)
        self.assertIn("external/fonts/NotoColorEmoji.ttf", emoji)
        self.assertIsNone(generated_producers("@build/core/canvas/pulp-bundled-unknown_data.hpp", REPO_ROOT))

    def test_dependency_generated_input_names_its_dependency(self):
        rc, out = self.gate([], [{"path": self.SDL_REVISION, "sha256": "a" * 64, "producer_paths": [],
                                  "producer_dependency": {"name": "sdl3", "source": "https://github.com/libsdl-org/SDL.git", "pin": "5ac37a8ffcf89da390404c1016833d56e2d67ae4"}}])
        self.assertEqual(rc, 0, out)
        rc, out = self.gate([], [{"path": self.SDL_REVISION, "sha256": "a" * 64, "producer_paths": []}])
        self.assertIn("no registered generator", out)


class MirroredLinkTests(unittest.TestCase):
    UNITS = REPO_ROOT / "tools/scripts/vellum_d3_units.json"

    def test_units_carry_their_framework_and_data_targets(self):
        from vellum_closure import unit_manifest_targets
        self.assertEqual(sorted(unit_manifest_targets(self.UNITS, "foundation")),
                         ["pulp-events", "pulp-platform", "pulp-runtime", "pulp-simd"])
        self.assertEqual(unit_manifest_targets(self.UNITS, "canvas"),
                         ["pulp-canvas", "pulp-bundled-fonts", "?pulp-bundled-noto-color-emoji"])
        self.assertEqual(unit_manifest_targets(self.UNITS, "gpu-device-api"),
                         ["pulp-gpu-device", "pulp-wgsl", "?pulp-skia-chromium-raw-ptr-compat"])
        self.assertEqual(unit_manifest_targets(self.UNITS, "render-3d"), ["pulp-render"])
        self.assertEqual(unit_manifest_targets(self.UNITS, "design-ir"), ["pulp-view-core"])
        self.assertNotIn("pulp-platform", unit_manifest_targets(self.UNITS, "view-platform"))

    def test_each_target_has_one_owner_and_source_aliases_resolve(self):
        from vellum_closure import unit_manifest_layout, unit_manifest_targets
        layout = unit_manifest_layout(self.UNITS)
        owners = {}
        for unit in layout:
            for target in unit["targets"]:
                self.assertNotIn(target, owners, (target, owners.get(target), unit["name"]))
                owners[target] = unit["name"]
        aliases = {unit["name"]: unit.get("alias_of") for unit in layout if unit.get("alias_of")}
        self.assertEqual(aliases, {"render-3d": "render-2d"})
        self.assertEqual(unit_manifest_targets(self.UNITS),
                         ["pulp-events", "pulp-platform", "pulp-runtime", "pulp-simd",
                          "pulp-gpu-device", "pulp-wgsl", "?pulp-skia-chromium-raw-ptr-compat",
                          "pulp-canvas", "pulp-bundled-fonts", "?pulp-bundled-noto-color-emoji", "pulp-render",
                          "pulp-state", "pulp-dataplane", "pulp-view-core", "pulp-design-import",
                          "pulp-view-script", "pulp-view-platform", "pulp-jsx-runtime-materialized-contract",
                          "pulp-jsx-runtime-materialized-emitter"])

    def test_duplicate_target_requires_an_explicit_alias(self):
        from vellum_closure import unit_manifest_layout
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "units.json"
            path.write_text(json.dumps({"schema": "pulp.vellum.d3-units.v1", "units": [
                {"name": "first", "targets": ["pulp-shared"]},
                {"name": "second", "targets": ["pulp-shared"]},
            ]}), encoding="utf-8")
            with self.assertRaisesRegex(SystemExit, "owned by both"):
                unit_manifest_layout(path)

    def test_carried_unit_chain_must_terminate_at_a_target_owner(self):
        from vellum_closure import unit_manifest_targets
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "units.json"
            path.write_text(json.dumps({"schema": "pulp.vellum.d3-units.v1", "units": [
                {"name": "first", "carried_by": "second"},
                {"name": "second", "carried_by": "first"},
            ]}), encoding="utf-8")
            with self.assertRaisesRegex(SystemExit, "cyclic D3 unit"):
                unit_manifest_targets(path, "first")

    def test_carried_unit_must_name_an_existing_unit(self):
        from vellum_closure import unit_manifest_layout
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "units.json"
            path.write_text(json.dumps({"schema": "pulp.vellum.d3-units.v1", "units": [
                {"name": "carried", "carried_by": "missing"},
            ]}), encoding="utf-8")
            with self.assertRaisesRegex(SystemExit, "carried_by must name an existing unit"):
                unit_manifest_layout(path)

    def test_carried_unit_cannot_name_itself(self):
        from vellum_closure import unit_manifest_layout
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "units.json"
            path.write_text(json.dumps({"schema": "pulp.vellum.d3-units.v1", "units": [
                {"name": "self", "carried_by": "self"},
            ]}), encoding="utf-8")
            with self.assertRaisesRegex(SystemExit, "carried_by must name another unit"):
                unit_manifest_layout(path)

    def test_alias_and_carried_units_cannot_claim_targets(self):
        from vellum_closure import unit_manifest_layout
        cases = [
            ([
                {"name": "owner", "targets": ["pulp-shared"]},
                {"name": "alias", "alias_of": "owner", "targets": ["pulp-shared"]},
            ], "alias unit alias must not declare targets"),
            ([
                {"name": "owner", "targets": ["pulp-shared"]},
                {"name": "carried", "carried_by": "owner", "targets": ["pulp-other"]},
            ], "carried unit carried must not declare targets"),
        ]
        for units, message in cases:
            with self.subTest(message=message), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "units.json"
                path.write_text(json.dumps({"schema": "pulp.vellum.d3-units.v1", "units": units}), encoding="utf-8")
                with self.assertRaisesRegex(SystemExit, message):
                    unit_manifest_layout(path)

    def test_allowlist_has_no_target_wide_debt_kind(self):
        entries = load_allowlist(REPO_ROOT / "tools/scripts/vellum_closure_allowlist.json")
        self.assertTrue(all(e["kind"] != "unmirrored" for e in entries))
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "a.json"
            path.write_text(json.dumps({"schema": "pulp.vellum.closure.allowlist.v1", "entries": [
                {"id": "x", "owner": "o", "debt_id": "d", "kind": "unmirrored", "match": "pulp-x", "exit_criterion": "e"}]}),
                encoding="utf-8")
            with self.assertRaises(SystemExit):
                load_allowlist(path)

    def test_gate_rejects_link_to_unmirrored_pulp_target(self):
        from vellum_closure import unmirrored_link_violations
        data = {"targets": [{"name": "pulp-canvas", "link_targets": ["pulp-platform", "pulp-runtime", "SkiaLib"]}]}
        self.assertEqual(unmirrored_link_violations(data, {"pulp-canvas", "pulp-platform", "pulp-runtime"}, None, set()), [])
        found = unmirrored_link_violations(data, {"pulp-canvas", "pulp-runtime"}, None, set())
        self.assertEqual(found, ["unmirrored Pulp target pulp-canvas -> pulp-platform"])

    def test_only_the_exact_edge_admits_an_unmirrored_link(self):
        from vellum_closure import unmirrored_link_violations
        edges = [{"id": "e", "owner": "carve-p4", "debt_id": "d", "kind": "edge", "match": "pulp-view-native->pulp-view-audio", "exit_criterion": "x"},
                 {"id": "t", "owner": "carve-p4", "debt_id": "d", "kind": "edge", "match": "pulp-view-native->pulp-timebase", "exit_criterion": "x"}]
        mirrored = {"pulp-view-native", "pulp-canvas"}
        native = {"targets": [{"name": "pulp-view-native", "link_targets": ["pulp-view-audio", "pulp-timebase"]}]}
        self.assertEqual(unmirrored_link_violations(native, mirrored, edges, set()), [])
        riding = {"targets": [{"name": "pulp-view-native", "link_targets": ["pulp-view-audio", "pulp-newthing"]}]}
        self.assertEqual(unmirrored_link_violations(riding, mirrored, edges, set()), ["unmirrored Pulp target pulp-view-native -> pulp-newthing"])
        planted = {"targets": [{"name": "pulp-canvas", "link_targets": ["pulp-timebase"]}]}
        self.assertEqual(unmirrored_link_violations(planted, mirrored, edges, set()), ["unmirrored Pulp target pulp-canvas -> pulp-timebase"])

    def test_view_platform_is_carried_by_the_audio_free_target(self):
        # pulp-view-native is the Pulp-kept umbrella that adds the audio widgets;
        # the view-platform unit carries pulp-view-platform, and no allowlist
        # entry admits an edge from either.
        from vellum_closure import unit_manifest_targets
        self.assertEqual(unit_manifest_targets(self.UNITS, "view-platform"), ["pulp-view-platform"])
        entries = load_allowlist(REPO_ROOT / "tools/scripts/vellum_closure_allowlist.json")
        self.assertEqual([e["id"] for e in entries if e["debt_id"] == "P4-view-audio"], [])
        self.assertEqual(view_umbrella_edge_admissions(entries), [])

    def test_view_umbrella_guard_refuses_every_bypass(self):
        base = {"owner": "o", "debt_id": "d", "kind": "edge", "exit_criterion": "x"}
        bypasses = [
            {"id": "prefix-all", "match": "pulp-view-platform->", "match_type": "prefix"},
            {"id": "prefix-audio", "match": "pulp-view-platform->pulp-a", "match_type": "prefix"},
            {"id": "prefix-above", "match": "pulp-view-", "match_type": "prefix"},
            {"id": "native-host", "match": "pulp-view-native->pulp-host"},
            {"id": "platform-format", "match": "pulp-view-platform->pulp-format"},
            {"id": "platform-audio", "match": "pulp-view-platform->pulp-view-audio"},
            {"id": "dataplane-as-prefix", "match": "pulp-view-platform->pulp-dataplane",
             "match_type": "prefix"},
            {"id": "dataplane-wrong-debt", "match": "pulp-view-platform->pulp-dataplane",
             "debt_id": "other"},
        ]
        for bypass in bypasses:
            with self.subTest(bypass=bypass["id"]):
                entry = {**base, **bypass}
                self.assertEqual(view_umbrella_edge_admissions([entry]), [bypass["id"]])
        exact = {**base, "id": "m2", "debt_id": "M2-dataplane",
                 "match": "pulp-view-platform->pulp-dataplane"}
        self.assertEqual(view_umbrella_edge_admissions([exact]), ["m2"])
        # Debts from other mirrored targets are outside this guard.
        other = {**base, "id": "core", "match": "pulp-view-core->pulp-dataplane"}
        self.assertEqual(view_umbrella_edge_admissions([other]), [])

    def test_view_core_data_plane_link_is_carried_by_a_mirrored_unit(self):
        # Pulp's view-core links pulp-dataplane. The mirror carries that link
        # only because the dataplane unit owns the target, earlier than
        # view-core; without it the mirrored view-core could not link, and
        # export-check refuses the closure. The unit is temporary and says when
        # it leaves.
        from vellum_closure import unit_manifest_layout, unmirrored_link_violations
        layout = unit_manifest_layout(REPO_ROOT / "tools/scripts/vellum_d3_units.json")
        names = [row["name"] for row in layout]
        dataplane = next(row for row in layout if row["name"] == "dataplane")
        self.assertEqual(dataplane["targets"], ["pulp-dataplane"])
        self.assertIn("vellum::value", dataplane.get("retire_after", ""))
        self.assertLess(names.index("state-core"), names.index("dataplane"))
        self.assertLess(names.index("dataplane"), names.index("view-core"))
        mirrored = {t for row in layout for t in row["targets"]}
        link = {"targets": [{"name": "pulp-view-core", "link_targets": ["pulp-dataplane"]}]}
        self.assertEqual(unmirrored_link_violations(link, mirrored, None, set()), [])
        self.assertEqual(
            unmirrored_link_violations(link, mirrored - {"pulp-dataplane"}, None, set()),
            ["unmirrored Pulp target pulp-view-core -> pulp-dataplane"])
        entries = load_allowlist(REPO_ROOT / "tools/scripts/vellum_closure_allowlist.json")
        self.assertEqual([e["id"] for e in entries if e.get("debt_id") == "M2-dataplane"], [])

    def test_retire_after_must_name_the_export(self):
        from vellum_closure import unit_manifest_layout
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "units.json"
            for bad in ("", "   ", 3):
                path.write_text(json.dumps({"schema": "pulp.vellum.d3-units.v1", "units": [
                    {"name": "foundation", "targets": ["pulp-runtime"], "retire_after": bad}]}),
                    encoding="utf-8")
                with self.assertRaisesRegex(SystemExit, "retire_after"):
                    unit_manifest_layout(path)

    def test_empty_allowlist_loads_and_malformed_entries_fail(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "a.json"
            path.write_text(json.dumps({"schema": "pulp.vellum.closure.allowlist.v1", "entries": []}), encoding="utf-8")
            self.assertEqual(load_allowlist(path), [])
            for payload in ({"schema": "pulp.vellum.closure.allowlist.v1"},
                            {"schema": "pulp.vellum.closure.allowlist.v1", "entries": {}}):
                path.write_text(json.dumps(payload), encoding="utf-8")
                with self.assertRaisesRegex(SystemExit, "entries must be a list"):
                    load_allowlist(path)

    def test_raw_ptr_compat_is_a_linux_and_windows_target_below_every_skia_consumer(self):
        from vellum_closure import unit_layer_violations, unit_manifest_layout, unmirrored_link_violations
        layout = unit_manifest_layout(self.UNITS)
        data = {"targets": [{"name": "pulp-gpu-device", "link_targets": ["pulp-skia-chromium-raw-ptr-compat"]},
                            {"name": "pulp-canvas", "link_targets": ["pulp-skia-chromium-raw-ptr-compat"]},
                            {"name": "pulp-skia-chromium-raw-ptr-compat", "link_targets": []}]}
        linux = {**data, "configure": gpu_configure(system="Linux", processor="x86_64")}
        mirrored, found = unit_layer_violations(linux, layout)
        self.assertEqual(found, [])
        self.assertEqual(unmirrored_link_violations(linux, mirrored, None, set()), [])
        windows = {**data, "configure": gpu_configure(system="Windows", processor="AMD64")}
        mirrored, found = unit_layer_violations(windows, layout)
        self.assertEqual(found, [])
        self.assertEqual(unmirrored_link_violations(windows, mirrored, None, set()), [])
        darwin = {**data, "configure": gpu_configure()}
        mirrored, found = unit_layer_violations(darwin, layout)
        self.assertTrue(any("only on Linux, Windows" in v for v in found))
        self.assertTrue(unmirrored_link_violations(darwin, mirrored, None, set()))
        forged = {"configure": linux["configure"], "targets": [{"name": "pulp-canvas", "link_targets": ["pulp-skia-evil"]}]}
        mirrored, _found = unit_layer_violations(forged, layout)
        self.assertTrue(unmirrored_link_violations(forged, mirrored, None, set()))

    def test_raw_ptr_compat_source_is_owned_by_exactly_one_unit(self):
        from vellum_closure import export_owned_file_violations, unit_manifest_layout
        source = "core/canvas/src/skia_chromium_raw_ptr_compat.cpp"
        owners = [u["name"] for u in unit_manifest_layout(self.UNITS) if source in u["owned_files"]]
        self.assertEqual(owners, ["gpu-device-api"])
        self.assertEqual(export_owned_file_violations([{"files": [source]}], ["gpu-device-api"]), [])
        self.assertEqual(export_owned_file_violations([{"files": [source]}], ["canvas"]),
                         [f"{source} belongs to D3 unit gpu-device-api, not canvas"])
        # The Linux optional target is declared by gpu-device, while the
        # source remains owned by gpu-device-api.  A combined export is valid
        # only when the carried owner is present; the carrier alone must not
        # silently reassign the source.
        self.assertEqual(export_owned_file_violations(
            [{"files": [source]}, {"files": [source]}],
            ["gpu-device-api", "gpu-device"], self.UNITS), [])
        self.assertEqual(export_owned_file_violations(
            [{"files": [source]}], ["gpu-device"], self.UNITS),
            [f"{source} belongs to D3 unit gpu-device-api, not gpu-device"])
        with tempfile.TemporaryDirectory() as td:
            twice = Path(td) / "units.json"
            twice.write_text(json.dumps({"schema": "pulp.vellum.d3-units.v1", "units": [
                {"name": "a", "targets": ["pulp-a"], "owned_files": [source]},
                {"name": "b", "targets": ["pulp-b"], "owned_files": [source]}]}), encoding="utf-8")
            with self.assertRaises(SystemExit):
                unit_manifest_layout(twice)

    def test_no_skia_consumer_sits_below_the_skia_unit(self):
        from vellum_closure import unit_layer_violations, unit_manifest_layout
        layout = unit_manifest_layout(self.UNITS)
        real = {"configure": gpu_configure(), "targets": [
            {"name": "pulp-gpu-device", "compile_definitions": ["PULP_HAS_SKIA=1", "SK_DAWN"], "link_targets": ["pulp-runtime"]},
            {"name": "pulp-runtime", "compile_definitions": [], "link_targets": []}]}
        self.assertEqual(unit_layer_violations(real, layout)[1], [])
        planted = {"configure": gpu_configure(), "targets": [
            {"name": "pulp-runtime", "compile_definitions": ["PULP_HAS_SKIA=1"], "link_targets": []}]}
        self.assertTrue(any("Skia consumer pulp-runtime" in v for v in unit_layer_violations(planted, layout)[1]))

    def test_links_follow_the_unit_order(self):
        from vellum_closure import unit_layer_violations, unit_manifest_layout
        layout = unit_manifest_layout(self.UNITS)
        names = [u["name"] for u in layout]
        self.assertLess(names.index("design-ir"), names.index("view-core"))
        self.assertLess(names.index("view-script"), names.index("view-platform"))
        real = {"configure": gpu_configure(), "targets": [
            {"name": "pulp-design-import", "link_targets": ["pulp-view-core", "pulp-canvas", "pulp-runtime"]},
            {"name": "pulp-view-native", "link_targets": ["pulp-view-script", "pulp-design-import"]},
            {"name": "pulp-view-core", "link_targets": ["pulp-canvas"]}, {"name": "pulp-canvas", "link_targets": ["pulp-runtime"]}]}
        self.assertEqual(unit_layer_violations(real, layout)[1], [])
        upward = {"configure": gpu_configure(), "targets": [{"name": "pulp-runtime", "link_targets": ["pulp-bundled-fonts"]}]}
        self.assertEqual(unit_layer_violations(upward, layout)[1], ["upward D3 link pulp-runtime (foundation) -> pulp-bundled-fonts (canvas)"])

    def test_a_link_cycle_fails_even_inside_one_unit(self):
        from vellum_closure import unit_layer_violations, unit_manifest_layout
        layout = unit_manifest_layout(self.UNITS)
        cycle = {"configure": gpu_configure(), "targets": [{"name": "pulp-canvas", "link_targets": ["pulp-bundled-fonts"]},
                                                           {"name": "pulp-bundled-fonts", "link_targets": ["pulp-canvas"]}]}
        found = unit_layer_violations(cycle, layout)[1]
        self.assertTrue(any(v.startswith("D3 link cycle") for v in found), found)
        self.assertFalse(any(v.startswith("upward") for v in found))

    def test_export_rejects_closures_that_link_an_unexported_pulp_target(self):
        from vellum_closure import export_unmirrored_links
        canvas = canvas_manifest(gpu_configure())
        foundation = {"targets": [{"name": "pulp-runtime"}, {"name": "pulp-simd"}], "transitive_link_targets": ["pulp-platform"]}
        self.assertEqual(export_unmirrored_links([foundation, canvas]), ["pulp-platform"])
        foundation["targets"].append({"name": "pulp-platform"})
        self.assertEqual(export_unmirrored_links([foundation, canvas]), [])


class PlatformScopedAllowlistTests(unittest.TestCase):
    def gate(self, system, link="pulp-midi"):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            manifest = root / "manifest.json"
            manifest.write_text(json.dumps({
                "schema": "pulp.vellum.closure.v1", "source_root": str(root), "files": [], "external_inputs": [],
                "targets": [{"name": "pulp-view-native", "link_targets": [link] if link else []}],
                "configure": gpu_configure(system=system),
            }), encoding="utf-8")
            allowlist = root / "allowlist.json"
            allowlist.write_text(json.dumps({"schema": "pulp.vellum.closure.allowlist.v1", "entries": [
                {"id": "linux-only", "owner": "test", "debt_id": "t", "kind": "edge", "match": "pulp-view-native->pulp-midi",
                 "platforms": ["Linux"], "exit_criterion": "test"}]}), encoding="utf-8")
            return run_gate(manifest, allowlist)

    def test_platform_scoped_entry_matches_only_on_its_platform(self):
        rc, out = self.gate("Linux")
        self.assertEqual(rc, 0, out)
        rc, out = self.gate("Darwin")
        self.assertEqual(rc, 1)
        self.assertIn("forbidden link pulp-view-native -> pulp-midi", out)

    def test_platform_scoped_entry_is_stale_on_its_platform_when_unused(self):
        rc, out = self.gate("Linux", link=None)
        self.assertEqual(rc, 1)
        self.assertIn("allowlist entry unused: linux-only", out)
        rc, out = self.gate("Darwin", link=None)
        self.assertEqual(rc, 0, out)


class GateScopeTests(unittest.TestCase):
    def test_cmake_closure_requires_the_unit_manifest(self):
        with tempfile.TemporaryDirectory() as td:
            manifest = Path(td) / "manifest.json"
            manifest.write_text(json.dumps({"schema": "pulp.vellum.closure.v1", "source_root": td, "build_dir": td, "files": [], "external_inputs": [],
                                            "targets": [{"name": "pulp-runtime", "link_targets": []}]}), encoding="utf-8")
            rc, out = run_gate(manifest)
            self.assertEqual(rc, 1)
            self.assertIn("pass --unit-manifest", out)


class ClosureMentionTests(unittest.TestCase):
    """A closure file naming a Pulp-owned subsystem fails before export, comments included."""

    def scan(self, text, name="tools/cmake/PulpX.cmake"):
        from vellum_closure import closure_mention_violations
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / name
            path.parent.mkdir(parents=True)
            path.write_text(text, encoding="utf-8")
            return closure_mention_violations({"source_root": td, "files": [name]})

    def test_comment_mention_of_a_product_target_fails(self):
        found = self.scan("# PulpUtils fails fast unless `pulp::format` already exists.\n")
        self.assertEqual(found, ["mirror-product-symbol mention tools/cmake/PulpX.cmake:1: pulp::format"])
        self.assertTrue(self.scan("// validated against pulp::signal::Fft\n", "core/render/x.hpp"))
        self.assertTrue(self.scan('#include <pulp/audio/buffer.hpp>\n', "core/canvas/x.cpp"))
        self.assertTrue(self.scan("target_link_libraries(x PRIVATE pulp-audio)\n"))
        self.assertTrue(self.scan('LINK_FLAGS "-framework CoreAudio"\n'))
        self.assertEqual(self.scan("# the plug-in adapter targets\n"), [])

    def test_design_import_comments_are_negative_controls(self):
        """The design-import closure must reject ownership-shaped comments too."""
        self.assertEqual(
            self.scan("// the format parser is pulp::format::detail::parse_double_c_locale\n",
                      "core/view/src/design_adherence.cpp"),
            ["mirror-product-symbol mention core/view/src/design_adherence.cpp:1: pulp::format"],
        )
        self.assertEqual(
            self.scan("// written by register_audio_widgets during editor setup\n",
                      "core/view/src/design_import_legacy_registry.cpp"),
            ["mirror-pulp-kept-symbol mention core/view/src/design_import_legacy_registry.cpp:1: register_audio_widgets"],
        )

    def test_files_without_a_code_suffix_are_scanned(self):
        for name in ("tools/run", "docs/notes.md", "tools/x.sh", "tools/x.ps1", "ui/x.ts", "ui/x.tsx",
                     "ci/x.yaml", "ci/x.yml", "core/x/CMakeLists.txt"):
            self.assertTrue(self.scan("uses pulp::audio here\n", name), name)

    def test_every_source_suffix_main_scanned_is_still_scanned(self):
        for name in ("core/x/a.hh", "core/x/a.hxx", "core/x/a.hpp.in", "tools/x.py", "ui/x.mjs"):
            self.assertEqual(self.scan("uses pulp::audio here\n", name),
                             [f"mirror-product-symbol mention {name}:1: pulp::audio"], name)

    def test_wgsl_shaders_are_scanned_as_text(self):
        # pulp-render embeds core/render/shaders/*.wgsl, so a WGSL file in a
        # closure is read for edges instead of refused as unclassified.
        self.assertEqual(self.scan("@fragment fn fs() {}\n", "core/render/shaders/a.wgsl"), [])
        self.assertEqual(self.scan("// mirrors pulp::audio here\n", "core/render/shaders/a.wgsl"),
                         ["mirror-product-symbol mention core/render/shaders/a.wgsl:1: pulp::audio"])

    def test_an_unclassified_suffix_is_refused(self):
        found = self.scan("int x;\n", "core/x/a.weird")
        self.assertEqual(found, ["mirror-unclassified-suffix core/x/a.weird: .weird is neither scanned nor declared binary"])
        self.assertEqual(self.scan("binary", "external/fonts/Inter.ttf"), [])

    def test_a_scanned_file_that_is_not_utf8_is_still_scanned(self):
        from vellum_closure import closure_mention_violations
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "core/x/a.cpp"
            path.parent.mkdir(parents=True)
            path.write_bytes(b"\xff\xfe // pulp::audio\n")
            self.assertEqual(closure_mention_violations({"source_root": td, "files": ["core/x/a.cpp"]}),
                             ["mirror-product-symbol mention core/x/a.cpp:1: pulp::audio"])

    def test_pulp_kept_includes_and_files_are_refused(self):
        self.assertTrue(any(v.startswith("mirror-pulp-kept-include") for v in
                            self.scan('#include "pulp/view/widgets/eq_curve_view.hpp"\n', "core/view/src/x.cpp")))
        self.assertTrue(any(v.startswith("mirror-pulp-kept-file") for v in
                            self.scan("int x;\n", "core/view/audio/src/meter.cpp")))
        self.assertEqual(self.scan("int x;\n", "core/view/src/label.cpp"), [])

    def test_gate_and_vellum_share_one_pattern_table(self):
        import vellum_closure
        table = json.loads((REPO_ROOT / "tools/scripts/vellum_mirror_edge_patterns.json").read_text(encoding="utf-8"))
        self.assertEqual(table["schema"], "pulp.vellum.mirror-edge-patterns.v1")
        self.assertEqual(set(table["content_patterns"]), {"mirror-product-include", "mirror-product-symbol",
                                                          "mirror-audio-framework-link", "mirror-pulp-kept-include",
                                                          "mirror-pulp-kept-symbol"})
        self.assertEqual(set(table["path_patterns"]), {"mirror-pulp-kept-file"})
        self.assertTrue({"", ".md", ".ps1", ".sh", ".ts", ".tsx", ".yaml", ".yml", ".txt",
                         ".hh", ".hxx", ".in", ".py", ".mjs"} <= set(table["suffixes"]))
        self.assertEqual(set(table["suffixes"]) & set(table["binary_suffixes"]), set())
        loaded = vellum_closure.mirror_edge_table()
        self.assertEqual({k: v.pattern for k, v in loaded["content"].items()}, table["content_patterns"])
        self.assertFalse(hasattr(vellum_closure, "CLOSURE_MENTION_PATTERNS"))

    def test_table_is_generated_from_its_sources(self):
        import vellum_mirror_edge_table as generator
        on_disk = (REPO_ROOT / "tools/scripts/vellum_mirror_edge_patterns.json").read_text(encoding="utf-8")
        self.assertEqual(generator.render(generator.generate(REPO_ROOT)), on_disk)

    def test_every_pulp_kept_view_header_include_is_refused(self):
        import vellum_mirror_edge_table as generator
        kept = generator.kept_include_paths(REPO_ROOT)
        # The headers the #92 review planted, plus its control.
        for named in ("pulp/view/audio_widgets.hpp", "pulp/view/register_audio_widgets.hpp",
                      "pulp/view/visualizers.hpp", "pulp/view/visualization_bridge.hpp",
                      "pulp/view/hosted_editor_attachment.hpp", "pulp/view/audio_inspector_panel.hpp"):
            self.assertIn(named, kept)
        # Every public view-audio header and every D3 pulp_kept header is in the set.
        audio = REPO_ROOT / "core/view/audio/include"
        on_disk = {p.relative_to(audio).as_posix() for p in audio.rglob("*.hpp")}
        self.assertTrue(on_disk)
        self.assertLessEqual(on_disk, set(kept))
        self.assertIn("pulp/view/inspector.hpp", kept)
        for header in kept:
            for spelled in (f"#include <{header}>\n", f'#include "{header}"\n', f"#import <{header}>\n"):
                found = self.scan(spelled, "core/canvas/x.cpp")
                self.assertTrue(any(v.startswith("mirror-pulp-kept-include") for v in found), (spelled, found))

    def test_every_pulp_kept_view_symbol_is_refused(self):
        import vellum_mirror_edge_table as generator
        symbols = generator.kept_symbols(REPO_ROOT)
        self.assertIn("register_audio_widgets", symbols)
        for symbol in symbols:
            found = self.scan(f"void f() {{ pulp::view::{symbol}(); }}\n", "core/canvas/x.cpp")
            self.assertTrue(any(v.startswith("mirror-pulp-kept-symbol") for v in found), (symbol, found))

    def test_every_pulp_kept_file_is_refused_by_path(self):
        import vellum_mirror_edge_table as generator
        files = generator.d3_kept_files(REPO_ROOT) + [
            p.relative_to(REPO_ROOT).as_posix() for p in (REPO_ROOT / "core/view/audio").rglob("*") if p.is_file()]
        self.assertIn("core/view/src/inspector.cpp", files)
        for rel in files:
            self.assertTrue(any(v.startswith("mirror-pulp-kept-file") for v in self.scan("int x;\n", rel)), rel)

    def test_view_headers_vellum_exports_are_not_kept(self):
        for header in ("pulp/view/widgets.hpp", "pulp/view/view.hpp", "pulp/view/label.hpp",
                       "pulp/view/design_import.hpp", "pulp/view/host_surfaces.hpp",
                       "pulp/view/inspector_facts.hpp", "pulp/view/script_inspector_port.hpp",
                       "pulp/view/visualizers_extra.hpp", "pulp/view/audio_widgets.hpp.in"):
            self.assertEqual(self.scan(f"#include <{header}>\n", "core/canvas/x.cpp"), [], header)
        for text in ("register_audio_widgets_count = 1;\n", "my_register_audio_widgets();\n",
                     "PULP_VIEW_HAS_AUDIO_WIDGETS\n"):
            self.assertEqual(self.scan(text, "core/canvas/x.cpp"), [], text)
        for rel in ("core/view/src/inspector_facts.cpp", "core/view/include/pulp/view/host_surfaces.hpp",
                    "core/view/src/label.cpp"):
            self.assertEqual(self.scan("int x;\n", rel), [], rel)

    def test_a_seam_debt_line_is_the_only_approved_exception(self):
        import vellum_mirror_edge_table as generator
        from vellum_closure import closure_mention_violations, mirror_edge_table
        table = json.loads((REPO_ROOT / "tools/scripts/vellum_mirror_edge_patterns.json").read_text(encoding="utf-8"))
        ledger = json.loads((REPO_ROOT / "docs/status/view-audio-seam-debts.json").read_text(encoding="utf-8"))
        debts = {entry["id"] for entry in ledger["entries"]}
        self.assertEqual(table["approved_exceptions"], [{
            "rule": "mirror-pulp-kept-include", "path": "core/view/include/pulp/view/widgets.hpp",
            "line": "#include <pulp/view/audio_widgets.hpp>", "debt": "vellum-header-audio-widgets-include"}, {
            "rule": "mirror-pulp-kept-include", "path": "core/view/include/vellum/view/widgets.hpp",
            "line": "#include <vellum/view/audio_widgets.hpp>", "debt": "vellum-header-audio-widgets-include"}])
        self.assertLessEqual({row["debt"] for row in table["approved_exceptions"]}, debts)
        widgets = "core/view/include/pulp/view/widgets.hpp"
        debt_line = (REPO_ROOT / widgets).read_text(encoding="utf-8").splitlines().index(
            "#include <pulp/view/audio_widgets.hpp>") + 1
        marker = f"{widgets}:{debt_line}:"
        with_exception = closure_mention_violations({"source_root": str(REPO_ROOT), "files": [widgets]})
        self.assertFalse([v for v in with_exception if marker in v], with_exception)
        # Without the exception the same real line is refused, and nothing else changes.
        bare = dict(mirror_edge_table(), exceptions=set())
        without = closure_mention_violations({"source_root": str(REPO_ROOT), "files": [widgets]}, bare)
        self.assertEqual([v for v in without if v not in with_exception],
                         [f"mirror-pulp-kept-include mention {marker} #include <pulp/view/audio_widgets.hpp>"])
        # The exception holds for that exact line of that file only.
        self.assertTrue(self.scan("#include <pulp/view/audio_widgets.hpp>\n", "core/canvas/x.cpp"))
        self.assertTrue(self.scan('#include "pulp/view/audio_widgets.hpp"\n', widgets))
        self.assertTrue(self.scan("#include <pulp/view/register_audio_widgets.hpp>\n", widgets))

    def test_free_function_extraction(self):
        from vellum_mirror_edge_table import free_functions
        text = (
            "#pragma once\n// void commented();\nnamespace pulp::view {\n"
            "void register_audio_widgets();\ninline float level(int db) noexcept { return 0; }\n"
            "class Meter { public: void set_level(float v); };\nstruct S { int f(); };\n"
            "namespace detail { int helper(const char* s); }\n}\n"
        )
        self.assertEqual(free_functions(text), {"register_audio_widgets", "level", "helper"})

    def test_export_closure_files_are_free_of_mentions(self):
        from vellum_closure import closure_mention_violations
        for rel in ("tools/cmake/PulpEmbedData.cmake", "core/render/include/pulp/render/gpu_compute.hpp"):
            self.assertEqual(closure_mention_violations({"source_root": str(REPO_ROOT), "files": [rel]}), [], rel)

    def test_export_refuses_a_closure_with_a_mention(self):
        from vellum_closure import exportable_closure
        with tempfile.TemporaryDirectory() as td:
            (Path(td) / "x.cmake").write_text("# needs pulp::format\n", encoding="utf-8")
            manifest = {**canvas_manifest(gpu_configure()), "source_root": td, "files": ["x.cmake"]}
            with self.assertRaises(SystemExit) as raised:
                exportable_closure(manifest, "canvas")
            self.assertIn("pulp::format", str(raised.exception))


class GeneratedDigestTests(unittest.TestCase):
    BUILD_INFO = "@build/core/runtime/generated/Release/pulp/runtime/build_info.hpp"
    PRELUDE_CPP = "@build/core/view/web_compat_preludes_gen.cpp"
    PRELUDE_HPP = "@build/core/view/web_compat_preludes_gen.hpp"

    def build_info(self, td, stamp, dirty="false"):
        path = Path(td) / f"build_info_{stamp}_{dirty}.hpp"
        path.write_text(f'inline constexpr std::string_view kBuildIso8601 = "{stamp}";\n'
                        f'inline constexpr bool kGitDirty = {dirty};\n'
                        f'inline constexpr std::string_view kStampLabel = "0.1 (Release, abc, {stamp})";\n', encoding="utf-8")
        return path

    def test_build_info_digest_ignores_the_configure_timestamp(self):
        from vellum_closure import generated_digest
        with tempfile.TemporaryDirectory() as td:
            first = generated_digest(self.BUILD_INFO, self.build_info(td, "2026-10-13T19:05:17Z"), REPO_ROOT)
            second = generated_digest(self.BUILD_INFO, self.build_info(td, "2026-10-14T08:00:00Z"), REPO_ROOT)
            dirty = generated_digest(self.BUILD_INFO, self.build_info(td, "2026-10-14T08:00:00Z", "true"), REPO_ROOT)
        self.assertEqual(first, second)
        self.assertEqual(first["normalization"], {"build_timestamp": "<build-timestamp>"})
        self.assertNotEqual(first["sha256"], dirty["sha256"])

    def test_binary_data_digest_does_not_depend_on_the_build(self):
        from vellum_closure import generated_digest
        rel = "@build/core/canvas/pulp-bundled-fonts_data_Inter_Regular_ttf.cpp"
        with tempfile.TemporaryDirectory() as td:
            missing = generated_digest(rel, Path(td) / "never-built.cpp", REPO_ROOT)
            out = Path(td) / "built.cpp"
            subprocess.run([__import__("sys").executable, str(REPO_ROOT / "tools/cmake/scripts/encode_binary_data.py"),
                            "--src", str(REPO_ROOT / "external/fonts/Inter-Regular.ttf"), "--out", str(out),
                            "--namespace", "pulp_bundled_fonts", "--var", "Inter_Regular_ttf"], check=True)
            built = generated_digest(rel, out, REPO_ROOT)
            self.assertEqual(missing, built)
            self.assertEqual(missing["sha256"], __import__("hashlib").sha256(out.read_bytes()).hexdigest())

    def test_view_prelude_digests_reproduce_without_build_outputs(self):
        from vellum_closure import generated_digest, mirrorable_generated_source, prelude_inputs
        import hashlib
        inputs = prelude_inputs(REPO_ROOT)
        self.assertIsNotNone(inputs)
        with tempfile.TemporaryDirectory() as recipe_td:
            recipe_output = Path(recipe_td) / "web_compat_preludes_gen.cpp"
            subprocess.run(
                [__import__("sys").executable, str(REPO_ROOT / "core/view/js/embed_js.py"),
                 str(recipe_output), *map(str, inputs)], check=True,
            )
            expected_cpp = hashlib.sha256(recipe_output.read_bytes()).hexdigest()
        names = [input_path.stem.replace("-", "_") for input_path in inputs]
        from vellum_closure import PRELUDE_HEADER_HEAD, PRELUDE_HEADER_TAIL
        self.assertIn("struct EmbeddedPrelude {", PRELUDE_HEADER_HEAD)
        expected_hpp_text = (
            PRELUDE_HEADER_HEAD
            + "".join(f"extern const EmbeddedPrelude {name};\n" for name in names)
            + PRELUDE_HEADER_TAIL
        )
        expected_hpp = hashlib.sha256(expected_hpp_text.encode("utf-8")).hexdigest()
        with tempfile.TemporaryDirectory() as td:
            missing = Path(td) / "never-built.cpp"
            cpp = generated_digest(self.PRELUDE_CPP, missing, REPO_ROOT)
            hpp = generated_digest(self.PRELUDE_HPP, Path(td) / "never-built.hpp", REPO_ROOT)
            stale = Path(td) / "stale.cpp"
            stale.write_text("stale output", encoding="utf-8")
            rebuilt = generated_digest(self.PRELUDE_CPP, stale, REPO_ROOT)
        self.assertEqual(cpp["sha256"], expected_cpp)
        self.assertEqual(hpp["sha256"], expected_hpp)
        self.assertEqual(cpp, rebuilt)
        self.assertTrue(mirrorable_generated_source(self.PRELUDE_CPP))
        self.assertFalse(mirrorable_generated_source("@build/core/view/other.cpp"))

    def test_view_prelude_digest_fails_closed_when_producer_is_incomplete(self):
        from vellum_closure import generated_digest
        with tempfile.TemporaryDirectory() as td:
            source = Path(td)
            (source / "core/view/cmake").mkdir(parents=True)
            (source / "core/view/js").mkdir(parents=True)
            (source / "core/view/cmake/PulpViewJsPreludes.cmake").write_text(
                "set(PULP_JS_PRELUDES ${CMAKE_CURRENT_SOURCE_DIR}/js/missing.js\n)\n", encoding="utf-8")
            (source / "core/view/js/embed_js.py").write_text("", encoding="utf-8")
            self.assertIsNone(generated_digest(self.PRELUDE_CPP, source / "out.cpp", source))
            self.assertIsNone(generated_digest("@build/core/view/unsupported.cpp", source / "out.cpp", source))

    def test_view_prelude_producer_rejects_unbound_or_duplicate_inputs(self):
        from vellum_closure import generated_digest
        with tempfile.TemporaryDirectory() as td:
            source = Path(td)
            (source / "core/view/cmake").mkdir(parents=True)
            shutil.copytree(REPO_ROOT / "core/view/js", source / "core/view/js")
            shutil.copy(REPO_ROOT / "core/view/cmake/PulpViewJsPreludes.cmake", source / "core/view/cmake")
            shutil.copy(REPO_ROOT / "core/view/js/embed_js.py", source / "core/view/js")
            producer = source / "core/view/cmake/PulpViewJsPreludes.cmake"
            original = producer.read_text(encoding="utf-8")
            expected_cpp = generated_digest(self.PRELUDE_CPP, source / "out.cpp", source)["sha256"]
            closing = "\n)"
            valid = original.replace(closing, "\n    # ${CMAKE_CURRENT_SOURCE_DIR}/js/commented.js\n)", 1)
            producer.write_text(valid, encoding="utf-8")
            self.assertEqual(generated_digest(self.PRELUDE_CPP, source / "out.cpp", source)["sha256"], expected_cpp)
            inline_comment = original.replace(
                "target_sources(pulp-view-script PRIVATE ${PULP_JS_EMBEDDED_SOURCE})",
                "target_sources(pulp-view-script PRIVATE ${PULP_JS_EMBEDDED_SOURCE}) # trailing comment",
                1,
            )
            producer.write_text(inline_comment, encoding="utf-8")
            baseline = generated_digest(self.PRELUDE_CPP, source / "out.cpp", source)
            self.assertIsNotNone(baseline)
            self.assertEqual(baseline["sha256"], generated_digest(self.PRELUDE_CPP, source / "out.cpp", source)["sha256"])
            producer.write_text(original.replace(closing, "\n    ${CMAKE_CURRENT_SOURCE_DIR}/js/extra-valid.js\n)", 1), encoding="utf-8")
            (source / "core/view/js/extra-valid.js").write_text("const extraValid = true;\n", encoding="utf-8")
            self.assertIsNotNone(generated_digest(self.PRELUDE_CPP, source / "out.cpp", source))
            producer.write_text(original, encoding="utf-8")
            separator_comment = original.replace(
                ")\nset(PULP_JS_EMBEDDED_HEADER",
                ") # separator\nset(PULP_JS_EMBEDDED_HEADER", 1,
            )
            producer.write_text(separator_comment, encoding="utf-8")
            self.assertEqual(generated_digest(self.PRELUDE_CPP, source / "out.cpp", source)["sha256"], expected_cpp)
            producer.write_bytes(original.replace("\n", "\r\n").encode("utf-8"))
            self.assertEqual(generated_digest(self.PRELUDE_CPP, source / "out.cpp", source)["sha256"], expected_cpp)
            producer.write_text(original.rstrip("\n"), encoding="utf-8")
            self.assertEqual(generated_digest(self.PRELUDE_CPP, source / "out.cpp", source)["sha256"], expected_cpp)
            for extra in ("    js/unbound.js\n", "    ${OTHER}/js/unbound.js\n", "    ${CMAKE_CURRENT_SOURCE_DIR}/js/css-colors.js\n"):
                producer.write_text(original.replace(closing, "\n" + extra + ")", 1), encoding="utf-8")
                self.assertIsNone(generated_digest(self.PRELUDE_CPP, source / "out.cpp", source), extra)
            for mutation in (
                "\nlist(APPEND PULP_JS_PRELUDES ${CMAKE_CURRENT_SOURCE_DIR}/js/css-colors.js)\n",
                "\nset(PULP_JS_PRELUDES ${CMAKE_CURRENT_SOURCE_DIR}/js/css-colors.js)\n",
                "\nLIST ( REMOVE_AT PULP_JS_PRELUDES 0 )\n",
                "\nlist ( POP_FRONT PULP_JS_PRELUDES )\n",
                "\nlist ( TRANSFORM PULP_JS_PRELUDES PREPEND nope )\n",
                "\nunset ( PULP_JS_PRELUDES )\n",
                "\nSET ( PULP_JS_PRELUDES ${CMAKE_CURRENT_SOURCE_DIR}/js/css-colors.js )\n",
                "\nset ( \"PULP_JS_PRELUDES\" ${CMAKE_CURRENT_SOURCE_DIR}/js/css-colors.js )\n",
                "\nset ( [[PULP_JS_PRELUDES]] ${CMAKE_CURRENT_SOURCE_DIR}/js/css-colors.js )\n",
                "\nunset ( \"PULP_JS_PRELUDES\" )\n",
                "\nstring ( APPEND PULP_JS_PRELUDES \";replaced\" )\n",
            ):
                producer.write_text(original + mutation, encoding="utf-8")
                self.assertIsNone(generated_digest(self.PRELUDE_CPP, source / "out.cpp", source), mutation)
            producer.write_text(original + "\nSET ( pulp_js_preludes ${CMAKE_CURRENT_SOURCE_DIR}/js/css-colors.js )\n", encoding="utf-8")
            self.assertIsNone(generated_digest(self.PRELUDE_CPP, source / "out.cpp", source))
            blocked = original.replace("set(PULP_JS_PRELUDES", "#[[\nset(PULP_JS_PRELUDES", 1)
            blocked = blocked.replace("\n)\n", "\n)\n]]\n", 1)
            producer.write_text(blocked, encoding="utf-8")
            self.assertIsNone(generated_digest(self.PRELUDE_CPP, source / "out.cpp", source))
            producer.write_text("if(FALSE)\n" + original + "endif()\n", encoding="utf-8")
            self.assertIsNone(generated_digest(self.PRELUDE_CPP, source / "out.cpp", source))
            producer.write_text(original.replace("extern const EmbeddedPrelude ${_prelude_var};", "extern const unsigned char* ${_prelude_var};"), encoding="utf-8")
            self.assertIsNone(generated_digest(self.PRELUDE_CPP, source / "out.cpp", source))
            adversarial_mutations = (
                ("NAME_WE -> NAME", original.replace("\"${_prelude}\" NAME_WE", "\"${_prelude}\" NAME", 1)),
                ("duplicate APPEND", original.replace(
                    'string(APPEND _pulp_prelude_decls "extern const EmbeddedPrelude ${_prelude_var};\\n")',
                    'string(APPEND _pulp_prelude_decls "extern const EmbeddedPrelude ${_prelude_var};\\n")\n'
                    'string(APPEND _pulp_prelude_decls "extern const EmbeddedPrelude ${_prelude_var};\\n")', 1)),
                ("changed header prelude", original.replace("#pragma once\\n", "#pragma changed\\n", 1)),
                ("extra custom output", original.replace(
                    "OUTPUT ${PULP_JS_EMBEDDED_SOURCE}",
                    "OUTPUT ${PULP_JS_EMBEDDED_SOURCE} ${CMAKE_CURRENT_BINARY_DIR}/extra.cpp", 1)),
                ("duplicate foreach input", original.replace(
                    "foreach(_prelude ${PULP_JS_PRELUDES})",
                    "foreach(_prelude ${PULP_JS_PRELUDES} ${PULP_JS_PRELUDES})", 1)),
                ("entire producer block comment", "#[[\n" + original + "\n]]\n"),
                ("entire equals-delimited block comment", "#[=[\n" + original + "\n]=]\n"),
                ("trailing raw text", original + "\nnot_a_cmake_command\n"),
                ("leading raw text", "EVIL\\n" + original),
                ("unterminated quoted argument", original + '\nset(foo "unterminated\n'),
                ("unterminated bracket comment", original + "\n#[=[ unterminated\n"),
                ("unterminated bracket argument", original + "\nset(foo [=[# not closed\n"),
                ("NBSP is not CMake whitespace", original.replace("set(PULP_JS_PRELUDES", "set\u00a0(PULP_JS_PRELUDES", 1)),
                ("vertical tab is not CMake whitespace", original.replace("set(PULP_JS_PRELUDES", "set\v(PULP_JS_PRELUDES", 1)),
                ("form feed is not CMake whitespace", original.replace("set(PULP_JS_PRELUDES", "set(PULP_JS_PRELUDES\f", 1)),
                ("consecutive commands without whitespace", original.replace(
                    ")\nset(PULP_JS_EMBEDDED_HEADER",
                    ")set(PULP_JS_EMBEDDED_HEADER", 1)),
                ("consecutive commands separated by spaces", original.replace(
                    ")\nset(PULP_JS_EMBEDDED_HEADER",
                    ") set(PULP_JS_EMBEDDED_HEADER", 1)),
                ("consecutive commands separated by tabs", original.replace(
                    ")\nset(PULP_JS_EMBEDDED_HEADER",
                    ")\tset(PULP_JS_EMBEDDED_HEADER", 1)),
                ("bracket comment command separator", original.replace(
                    ")\nset(PULP_JS_EMBEDDED_HEADER",
                    ")#[[x]]set(PULP_JS_EMBEDDED_HEADER", 1)),
                ("newline before command opening parenthesis", original.replace(
                    "set(PULP_JS_PRELUDES",
                    "set\n(PULP_JS_PRELUDES", 1)),
                ("bracket comment before command opening parenthesis", original.replace(
                    "set(PULP_JS_PRELUDES",
                    "set#[[x]](PULP_JS_PRELUDES", 1)),
            )
            for description, mutation in adversarial_mutations:
                producer.write_text(mutation, encoding="utf-8")
                self.assertIsNone(generated_digest(self.PRELUDE_CPP, source / "out.cpp", source), description)

    def test_target_manifest_only_exposes_the_supported_prelude_source(self):
        from vellum_closure import target_manifest
        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            (build / "core/view").mkdir(parents=True)
            (build / "vellum-unit-headers.txt").write_text("", encoding="utf-8")
            (build / "core/view/web_compat_preludes_gen.cpp").write_text("generated", encoding="utf-8")
            (build / "core/view/web_compat_preludes_gen.hpp").write_text("generated", encoding="utf-8")
            sources = [
                {"path": str(build / "core/view/web_compat_preludes_gen.cpp")},
                {"path": str(build / "core/view/unsupported.cpp")},
            ]
            target = {"name": "pulp-view-script", "type": "STATIC_LIBRARY", "sources": sources,
                      "sourceGroups": [{"sourceIndexes": [0, 1]}], "compileGroups": [], "dependencies": []}
            with unittest.mock.patch("vellum_closure.codemodel", return_value=({"name": "Release"}, {"id": target})):
                manifest = target_manifest(REPO_ROOT, build, ["pulp-view-script"])
        selected = manifest["targets"][0]["sources"]
        self.assertIn(self.PRELUDE_CPP, selected)
        self.assertNotIn("@build/core/view/unsupported.cpp", selected)
        prelude_sources = {
            path for path in manifest["files"]
            if path.startswith("core/view/js/") and path.endswith(".js")
        }
        self.assertEqual(len(prelude_sources), 26)
        self.assertEqual(
            prelude_sources,
            {
                str(path.relative_to(REPO_ROOT)).replace("\\", "/")
                for path in __import__("vellum_closure").prelude_inputs(REPO_ROOT)
            },
        )

    def test_target_manifest_refuses_unparseable_prelude_producer(self):
        from vellum_closure import target_manifest
        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            (build / "core/view").mkdir(parents=True)
            target = {"name": "pulp-view-script", "type": "STATIC_LIBRARY",
                      "sources": [], "sourceGroups": [], "compileGroups": [], "dependencies": []}
            with unittest.mock.patch("vellum_closure.codemodel", return_value=({"name": "Release"}, {"id": target})), \
                 unittest.mock.patch("vellum_closure.unit_header_manifests", return_value={}), \
                 unittest.mock.patch("vellum_closure.prelude_inputs", return_value=None):
                with self.assertRaisesRegex(SystemExit, "prelude producer could not be parsed"):
                    target_manifest(REPO_ROOT, build, ["pulp-view-script"])

    def test_export_refuses_a_generated_input_without_a_reproducible_digest(self):
        from vellum_closure import exportable_closure
        manifest = {**canvas_manifest(gpu_configure()), "generated_inputs": [
            {"path": "@build/core/view/web_compat_preludes_gen.cpp", "sha256": None,
             "producer_paths": ["core/view/cmake/PulpViewJsPreludes.cmake", "core/view/js/embed_js.py"]}]}
        with self.assertRaises(SystemExit) as raised:
            exportable_closure(manifest, "canvas")
        self.assertIn("reproducible digest", str(raised.exception))


class SkiaLinkInputTests(unittest.TestCase):
    def test_skia_consumer_records_skia_as_a_link_input(self):
        from vellum_closure import external_link_violations, fetchcontent_pins
        skia = fetchcontent_pins(REPO_ROOT)["skia"]
        link = skia_link(skia)
        inputs = [skia_input(skia)]
        canvas = {"name": "pulp-canvas", "compile_definitions": ["PULP_HAS_SKIA=1"], "external_link_inputs": [link]}
        self.assertEqual(external_link_violations({"targets": [canvas], "external_inputs": inputs}), [])
        self.assertTrue(external_link_violations({"targets": [{**canvas, "external_link_inputs": []}], "external_inputs": inputs}))
        self.assertTrue(external_link_violations({"targets": [{**canvas, "external_link_inputs": [{**link, "pin": "0" * 40}]}], "external_inputs": inputs}))
        self.assertTrue(external_link_violations({"targets": [{"name": "pulp-runtime", "compile_definitions": [], "external_link_inputs": [link]}], "external_inputs": inputs}))

    def test_candidate_link_requires_the_candidate_tuple_and_receipt(self):
        from vellum_closure import external_link_violations

        platform = "linux-x64"
        renderer = {"skia_commit": "1" * 40, "asset": {"sha256": "2" * 64}}
        active = fetchcontent_pins(REPO_ROOT)["skia"]
        with unittest.mock.patch("fetch_skia_for_release.candidate_renderer", return_value=renderer) as resolve:
            candidate = fetchcontent_pins(REPO_ROOT, candidate_platform=platform)["skia"]
            self.assertEqual(candidate, {**active, "pin": "1" * 40, "assets": ["2" * 64]})
            resolve.assert_called_once_with(platform, REPO_ROOT)

            def document(skia):
                return {"targets": [{"name": "pulp-canvas", "compile_definitions": ["PULP_HAS_SKIA=1"],
                                     "external_link_inputs": [skia_link(skia)]}],
                        "external_inputs": [skia_input(skia)]}

            good = document(candidate)
            self.assertEqual(external_link_violations(good, candidate_platform=platform), [])
            self.assertTrue(external_link_violations(good))
            for stale in (active, {**candidate, "pin": active["pin"]}, {**candidate, "assets": active["assets"]}):
                self.assertTrue(external_link_violations(document(stale), candidate_platform=platform))
            self.assertTrue(external_link_violations(good | {"external_inputs": []}, candidate_platform=platform))

    def test_normal_darwin_link_uses_the_m161_renderer_tuple(self):
        from vellum_closure import external_link_violations, fetchcontent_pins

        renderer = {"skia_commit": "1" * 40, "asset": {"sha256": "2" * 64}}
        active = fetchcontent_pins(REPO_ROOT)["skia"]
        with unittest.mock.patch("fetch_skia_for_release.candidate_renderer", return_value=renderer) as resolve:
            darwin = fetchcontent_pins(REPO_ROOT, renderer_platform="darwin-arm64")["skia"]
            self.assertEqual(darwin, {**active, "pin": "1" * 40, "assets": ["2" * 64]})
            resolve.assert_called_once_with("darwin-arm64", REPO_ROOT)
            link = skia_link(darwin)
            document = {"targets": [{"name": "pulp-canvas", "compile_definitions": ["PULP_HAS_SKIA=1"],
                                     "external_link_inputs": [link]}],
                        "external_inputs": [skia_input(darwin)]}
            self.assertEqual(external_link_violations(document, renderer_platform="darwin-arm64"), [])
            self.assertTrue(external_link_violations(document))

    def test_candidate_configure_rejects_a_different_target_or_missing_gpu(self):
        from vellum_closure import candidate_configure_violations

        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            for platform, system, processor in (
                ("darwin-arm64", "Darwin", "arm64"),
                ("linux-x64", "Linux", "x86_64"),
                ("linux-arm64", "Linux", "aarch64"),
                ("windows-x64", "Windows", "AMD64"),
                ("windows-arm64", "Windows", "arm64"),
                ("android-arm64-v8a", "Android", "aarch64"),
                ("android-x86_64", "Android", "x86_64"),
                ("ios-device-arm64", "iOS", "arm64"),
                ("ios-simulator-arm64", "iOS", "arm64"),
            ):
                with self.subTest(platform=platform):
                    generator = "arm64" if platform == "windows-arm64" else "x64"
                    (build / "CMakeCache.txt").write_text(
                        f"CMAKE_OSX_ARCHITECTURES:STRING=arm64\nCMAKE_GENERATOR_PLATFORM:INTERNAL={generator}\n",
                        encoding="utf-8")
                    good = gpu_configure(system=system, processor=processor)
                    self.assertEqual(candidate_configure_violations(platform, {"configure": good}, build), [])
                    if platform == "darwin-arm64":
                        off = gpu_configure(system=system, processor=processor, gpu_runtime=False)
                        self.assertTrue(candidate_configure_violations(platform, {"configure": off}, build))
                    bad = gpu_configure(system=system, processor="armv7")
                    self.assertTrue(candidate_configure_violations(platform, {"configure": bad}, build))
                    bad = gpu_configure(system=system, processor=processor, skia=False)
                    self.assertTrue(candidate_configure_violations(platform, {"configure": bad}, build))
                    if platform == "windows-arm64":
                        (build / "CMakeCache.txt").write_text(
                            "CMAKE_OSX_ARCHITECTURES:STRING=arm64\nCMAKE_GENERATOR_PLATFORM:INTERNAL=x64\n",
                            encoding="utf-8")
                        self.assertTrue(candidate_configure_violations(platform, {"configure": good}, build))
                    if platform.startswith("ios-"):
                        for architecture in ("", "x86_64"):
                            with self.subTest(platform=platform, architecture=architecture):
                                (build / "CMakeCache.txt").write_text(
                                    f"CMAKE_OSX_ARCHITECTURES:STRING={architecture}\n"
                                    "CMAKE_GENERATOR_PLATFORM:INTERNAL=x64\n",
                                    encoding="utf-8")
                                self.assertTrue(candidate_configure_violations(platform, {"configure": good}, build))

    def test_normal_darwin_configure_requires_native_arm64_gpu(self):
        from vellum_closure import darwin_arm64_platform_violations

        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            (build / "CMakeCache.txt").write_text(
                "CMAKE_OSX_ARCHITECTURES:STRING=arm64\n", encoding="utf-8")
            good = gpu_configure(system="Darwin", processor="arm64")
            self.assertEqual(darwin_arm64_platform_violations({"configure": good}, build), [])
            bad = gpu_configure(system="Darwin", processor="x86_64")
            self.assertTrue(darwin_arm64_platform_violations({"configure": bad}, build))
            off = gpu_configure(gpu_runtime=False)
            self.assertTrue(darwin_arm64_platform_violations({"configure": off}, build))
            (build / "CMakeCache.txt").write_text(
                "CMAKE_OSX_ARCHITECTURES:STRING=x86_64\n", encoding="utf-8")
            self.assertTrue(darwin_arm64_platform_violations({"configure": good}, build))

    def test_link_input_must_name_the_archive_by_path_and_digest(self):
        from vellum_closure import external_link_violations, fetchcontent_pins
        skia = fetchcontent_pins(REPO_ROOT)["skia"]
        canvas = {"name": "pulp-canvas", "compile_definitions": ["PULP_HAS_SKIA=1"]}
        good = skia_link(skia)
        inputs = [skia_input(skia)]
        self.assertEqual(external_link_violations({"targets": [{**canvas, "external_link_inputs": [good]}],
                                                   "external_inputs": inputs}), [])
        # A path and digest written by hand, with no receipt-verified external input behind them.
        self.assertIn("pulp-canvas Skia archive is not a receipt-verified external input",
                      external_link_violations({"targets": [{**canvas, "external_link_inputs": [good]}]}))
        for changed in ({"sha256": "c" * 64}, {"asset_sha256": "d" * 64}, {"path": inputs[0]["path"] + "x"}):
            with self.subTest(external_input=changed):
                self.assertTrue(external_link_violations({"targets": [{**canvas, "external_link_inputs": [good]}],
                                                          "external_inputs": [inputs[0] | changed]}))
        bad_archives = [
            None, {}, {"path": good["archive"]["path"]},
            {**good["archive"], "sha256": "z" * 64},
            {**good["archive"], "path": f"@external/skia/{'0' * 40}/build/lib/libskia.a"},
            {**good["archive"], "path": f"@external/skia/{skia['pin']}/build/include/SkCanvas.h"},
            {**good["archive"], "path": f"@external/skia/{skia['pin']}/../libskia.a"},
        ]
        for archive in bad_archives:
            with self.subTest(archive=archive):
                link = {key: value for key, value in good.items() if key != "archive"}
                if archive is not None:
                    link["archive"] = archive
                self.assertTrue(external_link_violations({"targets": [{**canvas, "external_link_inputs": [link]}],
                                                          "external_inputs": inputs}))

    def test_resolver_records_the_archive_and_refuses_missing_or_different_ones(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            asset = "e" * 64
            gen = root / f"skia/linux-x64-{asset}-receipt-v3"
            lib = gen / "build/linux-x64-gpu/lib/Release/libskia.a"
            (gen / "build/include").mkdir(parents=True)
            lib.parent.mkdir(parents=True)
            lib.write_bytes(b"archive")
            digest = __import__("hashlib").sha256(b"archive").hexdigest()
            (gen / ".skia-asset-sha256").write_text(asset + "\n", encoding="utf-8")

            def seal(files):
                (gen / ".skia-generation-manifest.json").write_text(
                    json.dumps({"asset_sha256": asset, "files": files}), encoding="utf-8")

            def link():
                return ExternalResolver(root, None, pins).external_link_input(gen / "build/include")

            pins = {"skia": {"source": "https://skia.googlesource.com/skia.git", "pin": "a" * 40, "assets": [asset]}}
            relative = "build/linux-x64-gpu/lib/Release/libskia.a"
            seal([{"path": relative, "sha256": digest, "size": 7}])
            self.assertEqual(link()["archive"], {"path": f"@external/skia/{'a' * 40}/{relative}", "sha256": digest})
            seal([])  # correct headers, empty receipt: no archive is named
            self.assertIsNone(link())
            seal([{"path": relative, "sha256": "0" * 64, "size": 7}])  # receipt digest differs from the bytes
            self.assertIsNone(link())
            seal([{"path": relative, "sha256": digest, "size": 7}])
            lib.write_bytes(b"different")  # the archive on disk was replaced
            self.assertIsNone(link())
            lib.unlink()  # the archive is missing
            self.assertIsNone(link())

    def test_resolver_accepts_a_sealed_explicit_destination(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            gen = root / "external/skia-build"
            asset = "f" * 64
            lib = gen / "build/linux-x64-gpu/lib/Release/libskia.a"
            (gen / "build/include").mkdir(parents=True)
            lib.parent.mkdir(parents=True)
            lib.write_bytes(b"archive")
            digest = __import__("hashlib").sha256(b"archive").hexdigest()
            (gen / ".skia-asset-sha256").write_text(asset + "\n", encoding="utf-8")
            (gen / ".skia-generation-manifest.json").write_text(
                json.dumps({"asset_sha256": asset, "files": [{
                    "path": "build/linux-x64-gpu/lib/Release/libskia.a",
                    "sha256": digest,
                }]}), encoding="utf-8")
            pins = {"skia": {"source": "https://skia.googlesource.com/skia.git",
                             "pin": "b" * 40, "assets": [asset]}}
            link = ExternalResolver(root, None, pins).external_link_input(gen / "build/include")
            self.assertEqual(link["archive"]["sha256"], digest)

    def test_ios_archive_follows_the_slice_the_configure_selects(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td).resolve()
            asset = "e" * 64
            gen = root / f"skia/ios-simulator-arm64-x86_64-{asset}-receipt-v3"
            (gen / "build/include").mkdir(parents=True)
            rows = []
            for slice_name in ("device-arm64", "simulator-arm64", "simulator-x86_64"):
                lib = gen / f"build/ios-gpu/lib/Release/{slice_name}/libskia.a"
                lib.parent.mkdir(parents=True)
                lib.write_bytes(slice_name.encode())
                rows.append({"path": lib.relative_to(gen).as_posix(),
                             "sha256": __import__("hashlib").sha256(slice_name.encode()).hexdigest(), "size": 1})
            (gen / ".skia-asset-sha256").write_text(asset + "\n", encoding="utf-8")
            (gen / ".skia-generation-manifest.json").write_text(
                json.dumps({"asset_sha256": asset, "files": rows}), encoding="utf-8")
            pins = {"skia": {"source": "https://skia.googlesource.com/skia.git", "pin": "a" * 40, "assets": [asset]}}

            def link(sysroot, architectures="arm64"):
                build = root / "build"
                build.mkdir(exist_ok=True)
                (build / "CMakeCache.txt").write_text(
                    f"CMAKE_OSX_SYSROOT:STRING={sysroot}\nCMAKE_OSX_ARCHITECTURES:STRING={architectures}\n", encoding="utf-8")
                return ExternalResolver(root, build, pins).external_link_input(gen / "build/include")

            self.assertTrue(link("iphonesimulator")["archive"]["path"].endswith("/simulator-arm64/libskia.a"))
            self.assertTrue(link("iphoneos18.0")["archive"]["path"].endswith("/device-arm64/libskia.a"))
            self.assertIsNone(link("iphonesimulator", "x86_64"))  # the arm64 slice is not what that configure links
            self.assertIsNone(link("macosx"))

    def test_a_missing_link_key_does_not_skip_the_check(self):
        from vellum_closure import external_link_violations
        canvas = {"name": "pulp-canvas", "compile_definitions": ["PULP_HAS_SKIA=1"]}
        self.assertEqual(external_link_violations({"targets": [canvas]}),
                         ["pulp-canvas compiles against Skia but records no Skia link input"])
        self.assertEqual(external_link_violations({"targets": [{"name": "pulp-runtime", "compile_definitions": []}]}), [])

    def test_non_skia_and_repeated_link_inputs_are_refused(self):
        from vellum_closure import external_link_violations, fetchcontent_pins
        skia = fetchcontent_pins(REPO_ROOT)["skia"]
        link = skia_link(skia)
        canvas = {"name": "pulp-canvas", "compile_definitions": ["PULP_HAS_SKIA=1"]}
        other = {**link, "dependency": "dawn"}
        self.assertIn("pulp-canvas records a link input other than Skia",
                      external_link_violations({"targets": [{**canvas, "external_link_inputs": [link, other]}]}))
        self.assertIn("pulp-canvas records more than one Skia link input",
                      external_link_violations({"targets": [{**canvas, "external_link_inputs": [link, link]}]}))
        self.assertTrue(external_link_violations({"targets": [{**canvas, "external_link_inputs": {"skia": link}}]}))


class AllowlistGateTests(unittest.TestCase):
    def test_unused_allowlist_entry_fails_the_gate(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            manifest = root / "manifest.json"
            manifest.write_text(json.dumps({
                "schema": "pulp.vellum.closure.v1", "source_root": str(root), "files": [], "targets": [],
                "external_inputs": [],
            }), encoding="utf-8")
            allowlist = root / "allowlist.json"
            allowlist.write_text(json.dumps({
                "schema": "pulp.vellum.closure.allowlist.v1",
                "entries": [{"id": "stale", "owner": "test", "debt_id": "stale",
                             "kind": "root", "match": "core/nothing/"}],
            }), encoding="utf-8")
            args = Namespace(
                manifest=[str(manifest)], allow=[], allow_include_edge=[],
                allow_include_prefix=[], allow_root_prefix=[], report_only=False,
                allowlist=str(allowlist), generate=False, unit_manifest=None, target=None,
                source_root=None, build_dir=None,
            )
            self.assertEqual(cmd_gate(args), 1)


class UnitHeaderManifestTests(unittest.TestCase):
    """A unit's public surface is its reviewed PULP_UNIT_HEADERS list."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.source = Path(self.tmp.name).resolve()
        for rel in ("core/rt/include/pulp/rt/used.hpp", "core/rt/include/pulp/rt/result.hpp",
                    "core/rt/include/pulp/rt/deep.hpp", "core/view/include/pulp/view/kept.hpp",
                    "core/view/include/pulp/view/core.hpp"):
            path = self.source / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("#pragma once\n", encoding="utf-8")
        self.targets = {
            "a": {"name": "pulp-rt", "paths": {"source": "core/rt"}},
            "b": {"name": "pulp-view-core", "paths": {"source": "core/view"}},
            "c": {"name": "pulp-view-tooling", "paths": {"source": "core/view"}},
        }

    def tearDown(self):
        self.tmp.cleanup()

    def manifests(self, rt, view=()):
        return {"pulp-rt": (self.source / "core/rt", list(rt)),
                "pulp-view-core": (self.source / "core/view", list(view))}

    def test_listed_headers_join_the_closure_even_when_no_source_includes_them(self):
        files, declared = unit_public_headers(self.targets, ["pulp-rt"], self.source, self.manifests(
            ["include/pulp/rt/used.hpp", "include/pulp/rt/result.hpp", "include/pulp/rt/deep.hpp"]))
        self.assertIn(self.source / "core/rt/include/pulp/rt/result.hpp", files)
        self.assertEqual(declared["pulp-rt"], ["core/rt/include/pulp/rt/deep.hpp", "core/rt/include/pulp/rt/result.hpp",
                                               "core/rt/include/pulp/rt/used.hpp"])

    def test_an_unlisted_header_in_a_units_own_directory_is_refused(self):
        with self.assertRaisesRegex(SystemExit, "core/rt/include/pulp/rt/result.hpp is not in any PULP_UNIT_HEADERS"):
            unit_public_headers(self.targets, ["pulp-rt"], self.source,
                                self.manifests(["include/pulp/rt/used.hpp", "include/pulp/rt/deep.hpp"]))

    def test_a_listed_header_that_does_not_exist_is_refused(self):
        with self.assertRaisesRegex(SystemExit, "lists include/pulp/rt/gone.hpp, which does not exist"):
            unit_public_headers(self.targets, ["pulp-rt"], self.source, self.manifests(
                ["include/pulp/rt/used.hpp", "include/pulp/rt/result.hpp", "include/pulp/rt/deep.hpp",
                 "include/pulp/rt/gone.hpp"]))

    def test_a_shared_directory_ships_only_the_list(self):
        # core/view also holds a Pulp-kept target, so its other headers stay out.
        files, _ = unit_public_headers(self.targets, ["pulp-view-core"], self.source,
                                       self.manifests([], ["include/pulp/view/core.hpp"]))
        self.assertEqual(files, {self.source / "core/view/include/pulp/view/core.hpp"})

    def test_configure_written_manifest_is_required_and_parsed(self):
        build = self.source / "build"
        build.mkdir()
        with self.assertRaisesRegex(SystemExit, "is missing"):
            unit_header_manifests(build)
        (build / "vellum-unit-headers.txt").write_text(
            f"pulp-rt\t{self.source}/core/rt\tinclude/pulp/rt/used.hpp;include/pulp/rt/result.hpp\n"
            f"pulp-gpu\t{self.source}/core/gpu\t\n", encoding="utf-8")
        parsed = unit_header_manifests(build)
        self.assertEqual(parsed["pulp-rt"][1], ["include/pulp/rt/used.hpp", "include/pulp/rt/result.hpp"])
        self.assertEqual(parsed["pulp-gpu"][1], [])


class GateFailClosedTests(unittest.TestCase):
    """Every gate branch that can pass by reading nothing must fail instead."""

    def gate(self, data, allowlist=None, files=None, root=None):
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            for rel, text in (files or {}).items():
                (base / rel).parent.mkdir(parents=True, exist_ok=True)
                (base / rel).write_text(text, encoding="utf-8")
            payload = {"schema": "pulp.vellum.closure.v1", "source_root": str(root or base), "files": [], "targets": [],
                       "missing_targets": [], "external_inputs": [], **data}
            payload = {k: v for k, v in payload.items() if v is not ...}
            manifest = base / "manifest.json"
            manifest.write_text(json.dumps(payload), encoding="utf-8")
            allowlist_path = None
            if allowlist is not None:
                allowlist_path = base / "allowlist.json"
                allowlist_path.write_text(json.dumps({"schema": "pulp.vellum.closure.allowlist.v1", "entries": allowlist}),
                                          encoding="utf-8")
            return run_gate(manifest, allowlist_path)

    def test_valid_empty_closure_passes(self):
        rc, out = self.gate({})
        self.assertEqual(rc, 0, out)

    def test_schema_is_required(self):
        for schema in (..., "garbage", "pulp.vellum.closure.v3"):
            rc, out = self.gate({"schema": schema})
            self.assertEqual(rc, 1, out)
            self.assertIn("closure schema must be pulp.vellum.closure.v1 or pulp.vellum.closure.v2", out)

    def test_missing_source_root_fails(self):
        for root in (..., "", "/nonexistent/vellum-closure-root"):
            rc, out = self.gate({"source_root": root, "files": ["core/view/src/a.cpp"]})
            self.assertEqual(rc, 1, out)
            self.assertIn("closure source_root is not an existing directory", out)

    def test_unreadable_listed_file_is_a_violation(self):
        for rel in ("core/view/src/gone.cpp", "core/view/gone.cmake"):
            rc, out = self.gate({"files": [rel]})
            self.assertEqual(rc, 1, out)
            self.assertIn(f"unreadable closure file {rel}", out)

    def test_listed_file_is_scanned(self):
        files = {"core/view/src/a.cpp": "#include <pulp/view/view.hpp>\n"}
        rc, out = self.gate({"files": list(files)}, files=files)
        self.assertEqual(rc, 0, out)
        files = {"core/view/src/a.cpp": "#include <pulp/audio/engine.hpp>\n"}
        rc, out = self.gate({"files": list(files)}, files=files)
        self.assertEqual(rc, 1, out)
        self.assertIn("forbidden include core/view/src/a.cpp:1: pulp/audio/engine.hpp", out)

    def test_forbidden_root_is_refused_without_a_readable_source_root(self):
        rc, out = self.gate({"files": ["core/audio/src/engine.cpp"]}, root="/nonexistent/vellum-closure-root")
        self.assertEqual(rc, 1, out)
        self.assertIn("forbidden closure root core/audio/src/engine.cpp", out)

    def test_forbidden_root_is_refused_unless_allowlisted(self):
        files = {"core/audio/src/engine.cpp": "int x;\n"}
        rc, out = self.gate({"files": list(files)}, files=files)
        self.assertEqual(rc, 1, out)
        self.assertIn("forbidden closure root core/audio/src/engine.cpp", out)
        entry = {"id": "audio-root", "owner": "test", "debt_id": "t", "kind": "root", "match": "core/audio/src/engine.cpp"}
        rc, out = self.gate({"files": list(files)}, allowlist=[entry], files=files)
        self.assertEqual(rc, 0, out)

    def test_missing_target_fails(self):
        rc, out = self.gate({"missing_targets": ["pulp-canvas"]})
        self.assertEqual(rc, 1, out)
        self.assertIn("missing target: pulp-canvas", out)

    def test_undefined_symbols_are_not_silently_accepted(self):
        rc, out = self.gate({"undefined_symbols": []})
        self.assertEqual(rc, 1, out)
        self.assertIn("undefined_symbols is not graded by the closure gate", out)

    def test_dot_source_root_is_this_checkout_from_any_cwd(self):
        rel = "core/canvas/include/pulp/canvas/affine_transform.hpp"
        cwd = os.getcwd()
        with tempfile.TemporaryDirectory() as td:
            os.chdir(td)
            try:
                rc, out = self.gate({"source_root": ".", "files": [rel]})
            finally:
                os.chdir(cwd)
        self.assertEqual(rc, 0, out)

    def test_allow_include_path_is_not_an_option(self):
        proc = subprocess.run(["python3", str(Path(__file__).with_name("vellum_closure.py")), "gate", "--manifest", "m.json",
                               "--allow-include-path", "core/"], capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(proc.returncode, 2, proc.stderr)
        self.assertIn("--allow-include-path", proc.stderr)


class ExportIntegrityTests(unittest.TestCase):
    def repo(self, td):
        repo = Path(td) / "repo"
        repo.mkdir()
        git = lambda *a: subprocess.run(["git", "-C", str(repo), *a], check=True, capture_output=True, text=True, encoding="utf-8").stdout.strip()
        git("init", "-q")
        (repo / "a.txt").write_text("a\n", encoding="utf-8")
        git("add", "a.txt")
        git("-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "-m", "a")
        (repo / "untracked.txt").write_text("u\n", encoding="utf-8")
        return repo, git("rev-parse", "HEAD")

    def test_untracked_closure_file_is_an_export_error(self):
        from vellum_closure import git_blob_rows
        with tempfile.TemporaryDirectory() as td:
            repo, head = self.repo(td)
            self.assertEqual([r["path"] for r in git_blob_rows(repo, head, ["a.txt"])], ["a.txt"])
            with self.assertRaisesRegex(SystemExit, "not a tracked file at .*: untracked.txt"):
                git_blob_rows(repo, head, ["a.txt", "untracked.txt"])
            self.assertEqual([r["path"] for r in git_blob_rows(repo, head, ["a.txt", "untracked.txt"], strict=False)], ["a.txt"])

    def test_commit_map_must_come_from_the_rewrite(self):
        from vellum_closure import export_commit_map
        pulp_sha, mirror_sha = "1" * 40, "2" * 40
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "commit-map"
            with self.assertRaisesRegex(SystemExit, "wrote no commit map"):
                export_commit_map(path, pulp_sha, mirror_sha)
            path.write_text(f"old new\n{pulp_sha} {'3' * 40}\n", encoding="utf-8")
            with self.assertRaisesRegex(SystemExit, "does not map"):
                export_commit_map(path, pulp_sha, mirror_sha)
            path.write_text(f"old new\n{pulp_sha} {mirror_sha}\n", encoding="utf-8")
            self.assertEqual(export_commit_map(path, pulp_sha, mirror_sha), path.read_bytes())

    @unittest.skipUnless(shutil.which("git-filter-repo"), "git-filter-repo is not installed")
    def test_filter_repo_commit_map_maps_the_exported_commit(self):
        from vellum_closure import export_commit_map
        with tempfile.TemporaryDirectory() as td:
            repo, head = self.repo(td)
            out = Path(td) / "out"
            subprocess.run(["git", "clone", "-q", "--no-local", str(repo), str(out)], check=True)
            git = lambda *a: subprocess.run(["git", "-C", str(out), *a], check=True, capture_output=True, text=True, encoding="utf-8").stdout.strip()
            git("update-ref", "refs/heads/export-source", head)
            git("checkout", "-q", "--detach", "export-source")
            subprocess.run(["git-filter-repo", "--force", "--path", "a.txt", "--path-rename", "a.txt:mirror/a.txt",
                            "--refs", "export-source"], cwd=out, check=True, capture_output=True)
            mirror_sha = git("rev-parse", "refs/heads/export-source")
            self.assertNotEqual(mirror_sha, head)
            export_commit_map(out / ".git" / "filter-repo" / "commit-map", head, mirror_sha)

    def test_an_existing_export_is_never_overwritten(self):
        from vellum_closure import claim_export_paths
        with tempfile.TemporaryDirectory() as td:
            receipt = Path(td) / "receipts" / "20261023-0123456789ab.json"
            claim_export_paths([receipt])
            receipt.parent.mkdir()
            receipt.write_text("{}", encoding="utf-8")
            with self.assertRaisesRegex(SystemExit, "an export with this id already exists"):
                claim_export_paths([Path(td) / "closures" / "20261023-0123456789ab", receipt])


HAS_FILTER_REPO = bool(shutil.which("git-filter-repo"))
PRUNED = "0" * 40


class PrunedSourceFixture(unittest.TestCase):
    """A history where ``pruned`` changes no exported path, so the rewrite prunes it."""

    OBJECT_FORMAT = "sha1"

    def setUp(self):
        self.td = tempfile.TemporaryDirectory()
        self.addCleanup(self.td.cleanup)
        self.repo = Path(self.td.name) / "repo"
        self.repo.mkdir()
        self.git("init", "-q", f"--object-format={self.OBJECT_FORMAT}")
        (self.repo / "tools" / "scripts").mkdir(parents=True)  # spelled in parts: not a script input
        self.base = self.commit({"a.txt": "a1\n", "b.txt": "b1\n", "tools/scripts/vellum_closure.py": "tool\n"})
        self.source = self.commit({"a.txt": "a2\n"})
        self.pruned = self.commit({"b.txt": "b2\n"})

    def git(self, *args, repo=None):
        return subprocess.run(["git", "-C", str(repo or self.repo), "-c", "user.name=t", "-c", "user.email=t@t", *args],
                              check=True, capture_output=True, text=True, encoding="utf-8").stdout.strip()

    def commit(self, files, message=None):
        for name, text in files.items():
            (self.repo / name).write_text(text, encoding="utf-8")
        self.git("add", *files)
        self.git("commit", "-q", "-m", message or ",".join(files))
        return self.git("rev-parse", "HEAD")

    def mapped(self, commit, pruned=PRUNED):
        """The maps git-filter-repo writes for this history, without running it; (dir, mirror commit).

        Exporting only ``a.txt``, ``base`` and ``source`` each get a rewritten
        commit and ``pruned`` maps to all-zero. The export ref lands on the
        rewrite of the newest kept ancestor. Mirror ids are placeholders: the
        refusal paths read them only as strings, and
        ``test_synthetic_maps_match_a_real_rewrite`` holds the shape to a real
        rewrite wherever git-filter-repo is installed.
        """
        history = [self.base, self.source, self.pruned]
        upto = history[:history.index(commit) + 1]
        width = len(self.base)
        kept = {self.base: "1" * width, self.source: "2" * width}
        path = Path(self.td.name) / f"mapped-{commit[:8]}"
        path.mkdir()
        (path / "commit-map").write_text(
            "old new\n" + "".join(f"{c} {kept.get(c, pruned)}\n" for c in upto), encoding="utf-8")
        mirror = kept[[c for c in upto if c in kept][-1]]
        (path / "ref-map").write_text(f"old new ref\n{commit} {mirror} refs/heads/export-source\n", encoding="utf-8")
        return path, mirror

    def rewrite(self, commit):
        """Rewrite ``commit`` exactly as export does; (filter-repo dir, mirror commit)."""
        out = Path(self.td.name) / f"out-{commit[:8]}"
        subprocess.run(["git", "clone", "-q", "--no-local", str(self.repo), str(out)], check=True)
        self.git("update-ref", "refs/heads/export-source", commit, repo=out)
        self.git("checkout", "-q", "--detach", "export-source", repo=out)
        subprocess.run(["git-filter-repo", "--force", "--path", "a.txt", "--path-rename", "a.txt:mirror/a.txt",
                        "--refs", "export-source"], cwd=out, check=True, capture_output=True)
        return out / ".git" / "filter-repo", self.git("rev-parse", "refs/heads/export-source", repo=out)

    def forged(self, real_dir, commit_rows=None, ref_map=None):
        """A filter-repo dir with a forged commit map and/or ref map; the real file where not forged."""
        path = Path(self.td.name) / f"forged-{len(list(Path(self.td.name).glob('forged-*')))}"
        path.mkdir()
        (path / "commit-map").write_text("old new\n" + "".join(f"{o} {n}\n" for o, n in commit_rows), encoding="utf-8") \
            if commit_rows is not None else shutil.copy(real_dir / "commit-map", path / "commit-map")
        if ref_map is None:
            shutil.copy(real_dir / "ref-map", path / "ref-map")
        elif ref_map is not False:
            (path / "ref-map").write_text(ref_map, encoding="utf-8")
        return path


class PrunedSha256SourceTests(PrunedSourceFixture):
    """13441-r7-f10: a SHA-256 history, with either width of the pruned zero ID."""

    OBJECT_FORMAT = "sha256"

    def test_pruned_sha256_commit_is_accepted_with_either_zero_width(self):
        from vellum_closure import export_source_mapping
        self.assertEqual(len(self.pruned), 64)
        # git-filter-repo writes 40 zeros even here; a native-width zero ID
        # must be recognized too rather than fall into the direct-map check.
        for zero in ("0" * 40, "0" * 64):
            with self.subTest(width=len(zero)):
                fr, mirror_sha = self.mapped(self.pruned, pruned=zero)
                _data, _ref_map, record = export_source_mapping(
                    fr, self.pruned, mirror_sha, self.repo, ["a.txt"])
                self.assertEqual(record["sha"], self.source)
                self.assertEqual(record["proof"]["commit_map_rows"],
                                 [f"{self.pruned} {zero}", f"{self.source} {mirror_sha}"])

    def mapped(self, commit, pruned=PRUNED):
        path, mirror = super().mapped(commit, pruned)
        target = path.with_name(path.name + f"-{len(pruned)}")
        path.rename(target)
        return target, mirror


class PrunedSourceRefusalTests(PrunedSourceFixture):
    """The source check reads only the maps and the Pulp history, so it runs without git-filter-repo."""

    def test_pruned_commit_is_accepted_with_its_proof(self):
        from vellum_closure import export_source_mapping
        fr, mirror_sha = self.mapped(self.pruned)
        data, ref_map, record = export_source_mapping(fr, self.pruned, mirror_sha, self.repo, ["a.txt"])
        self.assertEqual(data, (fr / "commit-map").read_bytes())
        self.assertNotIn(f"{self.pruned} {mirror_sha}", data.decode())  # no row is written in
        self.assertEqual(ref_map, (fr / "ref-map").read_bytes())
        self.assertEqual(record["sha"], self.source)
        proof = record["proof"]
        self.assertEqual(proof["ref_map_row"], f"{self.pruned} {mirror_sha} refs/heads/export-source")
        self.assertEqual(proof["commit_map_rows"], [f"{self.pruned} {PRUNED}", f"{self.source} {mirror_sha}"])
        self.assertTrue(proof["source_is_ancestor"] and proof["exported_paths_equal"])
        self.assertEqual(proof["exported_path_count"], 1)
        listing = f"a.txt 100644 {self.git('rev-parse', f'{self.source}:a.txt')}\n".encode()
        self.assertEqual(proof["exported_blobs_sha256"], hashlib.sha256(listing).hexdigest())

    def test_unpruned_commit_returns_the_map_with_no_record(self):
        from vellum_closure import export_source_mapping
        fr, mirror_sha = self.mapped(self.source)
        data, ref_map, record = export_source_mapping(fr, self.source, mirror_sha, self.repo, ["a.txt"])
        self.assertEqual(data, (fr / "commit-map").read_bytes())
        self.assertIsNone(ref_map)
        self.assertIsNone(record)

    def test_pruned_commit_whose_exported_content_differs_is_refused(self):
        from vellum_closure import export_source_mapping
        fr, mirror_sha = self.mapped(self.pruned)
        forged = self.forged(fr, [(self.base, mirror_sha), (self.pruned, "0" * 40)])
        with self.assertRaisesRegex(SystemExit, "exported paths differ"):
            export_source_mapping(forged, self.pruned, mirror_sha, self.repo, ["a.txt"])

    def test_mirror_source_that_is_not_an_ancestor_is_refused(self):
        from vellum_closure import export_source_mapping
        fr, mirror_sha = self.mapped(self.pruned)
        self.git("checkout", "-q", "-b", "side", self.base)
        side = self.commit({"a.txt": "a2\n"}, message="side")
        self.assertNotEqual(side, self.source)
        forged = self.forged(fr, [(side, mirror_sha), (self.pruned, "0" * 40)])
        with self.assertRaisesRegex(SystemExit, "is not an ancestor"):
            export_source_mapping(forged, self.pruned, mirror_sha, self.repo, ["a.txt"])
        forged = self.forged(fr, [(self.pruned, mirror_sha), (self.pruned, "0" * 40)])
        with self.assertRaisesRegex(SystemExit, "is not an ancestor"):  # R itself is not a strict ancestor
            export_source_mapping(forged, self.pruned, mirror_sha, self.repo, ["a.txt"])

    def test_pruned_commit_needs_the_ref_map_row(self):
        from vellum_closure import export_source_mapping
        fr, mirror_sha = self.mapped(self.pruned)
        with self.assertRaisesRegex(SystemExit, "wrote no ref map"):
            export_source_mapping(self.forged(fr, ref_map=False), self.pruned, mirror_sha, self.repo, ["a.txt"])
        wrong = f"old new ref\n{self.source} {mirror_sha} refs/heads/export-source\n"
        with self.assertRaisesRegex(SystemExit, "ref map does not move"):
            export_source_mapping(self.forged(fr, ref_map=wrong), self.pruned, mirror_sha, self.repo, ["a.txt"])

    def test_pruned_commit_with_no_or_two_mirror_sources_is_refused(self):
        from vellum_closure import export_source_mapping
        fr, mirror_sha = self.mapped(self.pruned)
        for sources in ([], [self.source, self.base]):
            forged = self.forged(fr, [*((row, mirror_sha) for row in sources), (self.pruned, "0" * 40)])
            with self.assertRaisesRegex(SystemExit, "not exactly one"):
                export_source_mapping(forged, self.pruned, mirror_sha, self.repo, ["a.txt"])



    def test_exported_blobs_are_compared_even_when_git_diff_reports_equal(self):
        import vellum_closure
        fr, mirror_sha = self.mapped(self.pruned)
        forged = self.forged(fr, [(self.base, mirror_sha), (self.pruned, PRUNED)])
        real_run = subprocess.run

        def diff_says_equal(cmd, *args, **kwargs):
            if "diff" in cmd and "--quiet" in cmd:
                return subprocess.CompletedProcess(cmd, 0)
            return real_run(cmd, *args, **kwargs)

        with unittest.mock.patch.object(vellum_closure.subprocess, "run", diff_says_equal), \
                self.assertRaisesRegex(SystemExit, "exported blobs differ"):
            vellum_closure.export_source_mapping(forged, self.pruned, mirror_sha, self.repo, ["a.txt"])


@unittest.skipUnless(HAS_FILTER_REPO, "git-filter-repo is not installed")
class PrunedSourceRewriteTests(PrunedSourceFixture):
    """End-to-end paths that need a real rewrite."""

    def test_synthetic_maps_match_a_real_rewrite(self):
        for commit in (self.source, self.pruned):
            fr, mirror_sha = self.rewrite(commit)
            mapped, mapped_mirror = self.mapped(commit)
            real_rows = [line.split() for line in (fr / "commit-map").read_text(encoding="utf-8").splitlines()]
            fake_rows = [line.split() for line in (mapped / "commit-map").read_text(encoding="utf-8").splitlines()]
            # filter-repo writes rows in no fixed order: compare which commits are kept or pruned
            self.assertEqual(real_rows[0], fake_rows[0])
            self.assertEqual(sorted((r[0], r[1] == PRUNED) for r in real_rows[1:]),
                             sorted((r[0], r[1] == PRUNED) for r in fake_rows[1:]))
            real_ref = (fr / "ref-map").read_text(encoding="utf-8").replace(mirror_sha, "<mirror>")
            fake_ref = (mapped / "ref-map").read_text(encoding="utf-8").replace(mapped_mirror, "<mirror>")
            self.assertIn(f"{commit} <mirror> refs/heads/export-source", real_ref)
            self.assertIn(f"{commit} <mirror> refs/heads/export-source", fake_ref)
            self.assertEqual(real_ref.splitlines()[0].split(), fake_ref.splitlines()[0].split())  # filter-repo pads its header

    def test_unpruned_commit_maps_directly_with_no_record(self):
        from vellum_closure import export_source_mapping
        fr, mirror_sha = self.rewrite(self.source)
        data, ref_map, record = export_source_mapping(fr, self.source, mirror_sha, self.repo, ["a.txt"])
        self.assertEqual(data, (fr / "commit-map").read_bytes())
        self.assertIsNone(ref_map)
        self.assertIsNone(record)

    def test_pruned_commit_exports_with_its_ref_map_and_equality_proof(self):
        from vellum_closure import export_commit_map, export_source_mapping
        fr, mirror_sha = self.rewrite(self.pruned)
        self.assertIn(f"{self.pruned} {'0' * 40}", (fr / "commit-map").read_text(encoding="utf-8"))
        with self.assertRaisesRegex(SystemExit, "does not map"):
            export_commit_map(fr / "commit-map", self.pruned, mirror_sha)
        data, ref_map, record = export_source_mapping(fr, self.pruned, mirror_sha, self.repo, ["a.txt"])
        self.assertEqual(data, (fr / "commit-map").read_bytes())
        self.assertNotIn(f"{self.pruned} {mirror_sha}", data.decode())
        self.assertEqual(ref_map, (fr / "ref-map").read_bytes())  # filter-repo's own ref map, shipped as written
        self.assertEqual(record["sha"], self.source)
        proof = record["proof"]
        self.assertEqual(proof["ref_map_row"], f"{self.pruned} {mirror_sha} refs/heads/export-source")
        self.assertEqual(proof["commit_map_rows"], [f"{self.pruned} {'0' * 40}", f"{self.source} {mirror_sha}"])
        self.assertTrue(proof["source_is_ancestor"] and proof["exported_paths_equal"])
        self.assertEqual(proof["exported_path_count"], 1)

    def export_landing(self, commit):
        """Run cmd_export on ``commit``; (receipt, landing). The closure checks it applies are not under test."""
        import vellum_closure
        manifest = Path(self.td.name) / "unit.json"
        manifest.write_text(json.dumps({"files": ["a.txt"]}), encoding="utf-8")
        args = Namespace(repo=str(self.repo), manifest=[str(manifest)], unit_name=["unit"], pulp_sha=commit,
                         output=str(Path(self.td.name) / f"export-{commit[:8]}"), landing=str(Path(self.td.name) / f"landing-{commit[:8]}"),
                         mirror_root="mirror", mirror_ref="refs/heads/mirror/pulp-framework", dry_run=False,
                         rename_map=None, cpu_only_unit=[])
        with unittest.mock.patch.object(vellum_closure, "exportable_closure", lambda m, *_: dict(m)), \
                unittest.mock.patch.object(vellum_closure, "export_owned_file_violations", lambda *_: []), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(vellum_closure.cmd_export(args), 0)
        landing = Path(args.landing)
        return json.loads(next((landing / "provenance/mirror/receipts").glob("*.json")).read_text(encoding="utf-8")), landing

    # Vellum tools/provenance/verify_mirror_export.py RECEIPT_KEYS: an exact set.
    VELLUM_RECEIPT_KEYS = {"schema", "export_id", "pulp_repository", "pulp_sha", "mirror_ref", "mirror_sha",
                           "mirror_tree", "rename", "commit_map", "units", "files", "generated_inputs", "tool",
                           "created_at"}

    def test_unpruned_receipt_keeps_exactly_the_keys_vellum_checks(self):
        receipt, landing = self.export_landing(self.source)
        self.assertEqual(set(receipt), self.VELLUM_RECEIPT_KEYS)
        self.assertFalse((landing / "provenance/mirror/ref-maps").exists())

    def test_pruned_receipt_adds_one_mirror_source_field(self):
        unpruned, _ = self.export_landing(self.source)
        receipt, landing = self.export_landing(self.pruned)
        self.assertEqual(set(receipt) - self.VELLUM_RECEIPT_KEYS, {"mirror_source"})
        self.assertEqual(receipt["pulp_sha"], self.pruned)  # pulp_sha stays R
        self.assertEqual(receipt["mirror_sha"], unpruned["mirror_sha"])
        source = receipt["mirror_source"]
        self.assertEqual(set(source), {"sha", "ref_map", "proof"})
        self.assertEqual(source["sha"], self.source)
        ref_map = landing / source["ref_map"]["path"]
        self.assertEqual(source["ref_map"]["path"], f"provenance/mirror/ref-maps/{receipt['export_id']}.txt")
        self.assertEqual(source["ref_map"]["sha256"], hashlib.sha256(ref_map.read_bytes()).hexdigest())
        self.assertIn(f"{self.pruned} {receipt['mirror_sha']} refs/heads/export-source", ref_map.read_text(encoding="utf-8"))
        self.assertEqual([row["blob"] for row in receipt["files"]], [self.git("rev-parse", f"{self.source}:a.txt")])

class ClosureCtestWiringTests(unittest.TestCase):
    def test_manifest_readers_require_the_boundary_fixture(self):
        # DEPENDS only orders tests; a filtered run would grade a stale manifest.
        import re
        text = (REPO_ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        gpu_branch = text[text.index("add_test(NAME pulp.vellum-closure-boundary"):text.index("    else()\n        # Register the gate")]

        def props(test):
            match = re.search(r"set_tests_properties\(" + re.escape(test) + r" PROPERTIES(.*?)\)", gpu_branch, re.S)
            self.assertIsNotNone(match, test)
            return match.group(1)

        self.assertIn("FIXTURES_SETUP pulp-vellum-closure-manifest", props("pulp.vellum-closure-boundary"))
        for test in ("pulp.vellum-closure-gate", "pulp.vellum-view-core-pulp-kept"):
            self.assertIn("FIXTURES_REQUIRED pulp-vellum-closure-manifest", props(test), test)
            self.assertNotIn("DEPENDS", props(test), test)


class MirrorEdgeRootTests(unittest.TestCase):
    """The edge rules follow the table's roots, so a renamed mirror is still scanned."""

    SPELLINGS = (("pulp",), ("vellum",), ("pulp", "vellum"))

    def setUp(self):
        import vellum_mirror_edge_table as generator
        self.generator = generator
        self.table = json.loads((REPO_ROOT / "tools/scripts/vellum_mirror_edge_patterns.json").read_text(encoding="utf-8"))

    def spelled(self, names):
        return self.generator.generate(REPO_ROOT, {kind: names for kind in self.generator.ROOT_KINDS})

    def rules(self, table):
        return {**table["content_patterns"], **table["path_patterns"]}

    def test_the_shipped_table_reads_both_spellings(self):
        # Pulp source and today's mirror spell pulp; the renamed mirror spells vellum.
        both = ("pulp", "vellum")
        self.assertEqual(self.generator.table_roots(self.table),
                         {"namespace": both, "include": both, "target": both})
        self.assertEqual(self.generator.render(self.spelled(both)),
                         (REPO_ROOT / "tools/scripts/vellum_mirror_edge_patterns.json").read_text(encoding="utf-8"))

    def test_a_renamed_seam_debt_line_is_exempt_only_through_its_respelled_row(self):
        from vellum_closure import closure_mention_violations, mirror_edge_table
        widgets = "core/view/include/vellum/view/widgets.hpp"
        debt_line = "#include <vellum/view/audio_widgets.hpp>"
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / widgets
            path.parent.mkdir(parents=True)
            path.write_text(f"#pragma once\n{debt_line}\n", encoding="utf-8")
            scan = {"source_root": td, "files": [widgets]}
            table = mirror_edge_table()
            self.assertEqual(closure_mention_violations(scan, table), [])
            # Without the respelled row the renamed line is refused, as the
            # pulp-spelled row alone cannot exempt it.
            pulp_only = dict(table, exceptions={row for row in table["exceptions"] if "vellum" not in row[1]})
            self.assertEqual(closure_mention_violations(scan, pulp_only),
                             [f"mirror-pulp-kept-include mention {widgets}:2: {debt_line}"])
            # The respelled row exempts that exact line of that file only.
            path.write_text("#include <vellum/view/register_audio_widgets.hpp>\n", encoding="utf-8")
            self.assertTrue(closure_mention_violations(scan, table))
            other = "core/view/include/vellum/view/view.hpp"
            (Path(td) / other).write_text(f"{debt_line}\n", encoding="utf-8")
            self.assertTrue(closure_mention_violations({"source_root": td, "files": [other]}, table))

    def test_every_rule_has_controls(self):
        controls = self.table["controls"]
        self.assertEqual(set(controls), set(self.rules(self.table)))
        for rule, texts in controls.items():
            self.assertTrue(texts, rule)

    def test_every_control_matches_its_rule_under_every_spelling(self):
        for names in self.SPELLINGS:
            table = self.spelled(names)
            for rule, pattern in self.rules(table).items():
                compiled = re.compile(pattern)
                templates = table["controls"].get(rule, [])
                with self.subTest(spelling=names, rule=rule):
                    self.assertTrue(templates, f"{rule} has no control, so nothing proves it can match")
                for template in templates:
                    for name in names:
                        text = self.generator.instantiate(template, name)
                        with self.subTest(spelling=names, rule=rule, control=text):
                            self.assertTrue(compiled.search(text))

    def test_a_respelled_table_spells_no_other_root(self):
        for rule, pattern in self.rules(self.spelled(("vellum",))).items():
            self.assertNotIn("pulp", pattern.lower(), rule)

    def test_the_gate_refuses_a_renamed_edge_under_the_renamed_table(self):
        from vellum_closure import closure_mention_violations, mirror_edge_table
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "table.json"
            path.write_text(self.generator.render(self.spelled(("pulp", "vellum"))), encoding="utf-8")
            table = mirror_edge_table(path)
            (Path(td) / "x.cpp").write_text("#include <vellum/midi/midi_event.hpp>\n", encoding="utf-8")
            (Path(td) / "y.cpp").write_text("#include <pulp/midi/midi_event.hpp>\n", encoding="utf-8")
            for rel in ("x.cpp", "y.cpp"):
                found = closure_mention_violations({"source_root": td, "files": [rel]}, table)
                self.assertTrue(any(v.startswith("mirror-product-include") for v in found), (rel, found))
            # The shipped table reads both spellings.
            found = closure_mention_violations({"source_root": td, "files": ["x.cpp"]})
            self.assertTrue(any(v.startswith("mirror-product-include") for v in found), found)

    def test_roots_are_validated(self):
        for roots in ({}, {"namespace": ["pulp"], "include": ["pulp"]},
                      {"namespace": [], "include": ["pulp"], "target": ["pulp"]},
                      {"namespace": ["pu|lp"], "include": ["pulp"], "target": ["pulp"]}):
            with self.subTest(roots=roots), self.assertRaises(SystemExit):
                self.generator.table_roots({"roots": roots})


class WebSplitFixture:
    """A source tree, a fake Emscripten configure and a fake native configure.

    The tree has core/ sources for two units, a core/view/audio directory that
    only a Pulp-kept target compiles, and an entry source in the demo
    directory. Each build directory holds what CMake's file API writes; the
    Emscripten one also holds a cache, a CMakeSystem.cmake and an emsdk
    checkout, which is how the configure's identity is read.
    """

    UNITS = {"schema": "pulp.vellum.d3-units.v1", "units": [
        {"name": "gpu-device", "targets": ["pulp-gpu-device"]},
        {"name": "render-2d", "targets": ["pulp-render"]},
        {"name": "view-core", "targets": ["pulp-view-core"]},
    ]}
    FLAGS = ("-O2 -sEXPORTED_FUNCTIONS=['_malloc','_demo_init','_never_defined','_calls_it','_pulp_web_on_key'] "
             "-sEXPORTED_RUNTIME_METHODS=['ccall']")

    def __init__(self, root: Path, kind: str = "EXECUTABLE", extra_sources: tuple[str, ...] = (),
                 extra_claims: dict[str, list[str]] | None = None):
        self.root = root
        self.source = root / "src"
        self.build = root / "build"
        self.native = root / "native"
        files = {
            "core/render/CMakeLists.txt": "add_library(pulp-render)\nadd_library(pulp-gpu-device)\n",
            "core/render/src/surface.cpp": "int surface() { return 1; }\n",
            "core/render/src/loop.cpp": "int loop() { return 2; }\n",
            "core/view/CMakeLists.txt": "add_library(pulp-view-core)\n",
            "core/view/src/view.cpp": (
                "#include <pulp/render/surface.hpp>\n"
                "#include <yoga/Yoga.h>\n"
                "EM_JS(void, pulp_web_flash, (int n), { console.log(n); });\n"
                "EMSCRIPTEN_KEEPALIVE void pulp_web_on_key(const char* key, int down) {}\n"
                "void helper() {\n  free(nullptr);\n  if (calls_it(1)) {\n  }\n}\n"),
            "core/view/audio/CMakeLists.txt": "add_library(pulp-view-audio)\n",
            "core/view/audio/src/meter.cpp": "int meter() { return 3; }\n",
            "core/render/include/pulp/render/surface.hpp": "#pragma once\n",
            "core/signal/include/pulp/signal/fft.hpp": "#pragma once\n",
            "demo/entry.cpp": "extern \"C\" int demo_init() { return 0; }\n",
        }
        for rel, text in files.items():
            path = self.source / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        self.units = root / "units.json"
        self.units.write_text(json.dumps(self.UNITS), encoding="utf-8")
        self._web_build(kind, extra_sources)
        self._native_build(extra_claims or {})

    def _reply(self, build: Path, targets: list[dict]) -> None:
        reply = build / ".cmake/api/v1/reply"
        reply.mkdir(parents=True)
        for index, target in enumerate(targets):
            (reply / f"target-{index}.json").write_text(json.dumps(target), encoding="utf-8")
        (reply / "codemodel-v2-1.json").write_text(json.dumps({
            "paths": {"source": str(self.source if build == self.native else self.source), "build": str(build)},
            "configurations": [{"name": "Release", "targets": [
                {"jsonFile": f"target-{i}.json"} for i in range(len(targets))]}]}), encoding="utf-8")
        (reply / "index-1.json").write_text(json.dumps({"reply": {
            "codemodel-v2": {"kind": "codemodel", "jsonFile": "codemodel-v2-1.json"}}}), encoding="utf-8")

    def _web_build(self, kind: str, extra_sources: tuple[str, ...]) -> None:
        sources = ["core/render/src/surface.cpp", "core/render/src/loop.cpp", "core/view/src/view.cpp",
                   "demo/entry.cpp", *extra_sources]
        common = [0, 2, *range(3, len(sources))]
        fragments = [{"fragment": "-O3 -DNDEBUG -std=gnu++20"}, {"fragment": "-O2"}]
        includes = [{"path": str(self.source / "core/render/include")},
                    {"path": str(self.source / "core/signal/include")},
                    {"path": str(self.source / "demo")}]
        defines = [{"define": "PULP_ENABLE_JS=0"}]
        self._reply(self.build, [{
            "name": "DemoUi", "id": "DemoUi::@1", "type": kind, "paths": {"source": "demo", "build": "demo"},
            "sources": [{"path": str(self.source / rel)} for rel in sources],
            "sourceGroups": [{"sourceIndexes": list(range(len(sources)))}],
            "compileGroups": [
                {"language": "CXX", "sourceIndexes": common, "includes": includes, "defines": defines,
                 "compileCommandFragments": fragments},
                # loop.cpp carries a per-source option, as css_weight_font_manager.cpp does.
                {"language": "CXX", "sourceIndexes": [1], "includes": includes, "defines": defines,
                 "compileCommandFragments": [*fragments, {"fragment": "-fno-rtti"}]}],
            "dependencies": [],
            "link": {"commandFragments": [{"fragment": self.FLAGS, "role": "flags"}]},
        }])
        sdk = self.root / "emsdk"
        (sdk / "upstream/emscripten").mkdir(parents=True)
        (sdk / "upstream/emscripten/emscripten-version.txt").write_text('"6.0.2"\n', encoding="utf-8")
        subprocess.run(["git", "init", "-q", str(sdk)], check=True)
        (sdk / "emsdk.py").write_text("# emsdk\n", encoding="utf-8")
        subprocess.run(["git", "-C", str(sdk), "add", "emsdk.py"], check=True)
        subprocess.run(["git", "-C", str(sdk), "-c", "user.name=t", "-c", "user.email=t@example.invalid",
                        "-c", "commit.gpgsign=false", "commit", "-q", "-m", "x"], check=True)
        self.sdk_commit = subprocess.run(["git", "-C", str(sdk), "rev-parse", "HEAD"], check=True,
                                         capture_output=True, text=True, encoding="utf-8").stdout.strip()
        (self.build / "CMakeCache.txt").write_text(
            "CMAKE_BUILD_TYPE:STRING=Release\n"
            f"CMAKE_TOOLCHAIN_FILE:FILEPATH={sdk}/upstream/emscripten/cmake/Modules/Platform/Emscripten.cmake\n",
            encoding="utf-8")
        system = self.build / "CMakeFiles/3.30.0"
        system.mkdir(parents=True)
        (system / "CMakeSystem.cmake").write_text(
            'set(CMAKE_SYSTEM_NAME "Emscripten")\nset(CMAKE_SYSTEM_PROCESSOR "x86")\n', encoding="utf-8")

    def _native_build(self, extra_claims: dict[str, list[str]]) -> None:
        def target(name, directory, sources):
            return {"name": name, "id": f"{name}::@1", "type": "STATIC_LIBRARY",
                    "paths": {"source": directory, "build": directory},
                    "sources": [{"path": s} for s in sources]}
        claims = {"pulp-render": ["core/render/src/surface.cpp"], "pulp-gpu-device": [],
                  "pulp-view-core": ["core/view/src/view.cpp"],
                  "pulp-view-audio": ["core/view/audio/src/meter.cpp"]}
        for name, extra in extra_claims.items():
            claims[name] = [*claims[name], *extra]
        dirs = {"pulp-render": "core/render", "pulp-gpu-device": "core/render",
                "pulp-view-core": "core/view", "pulp-view-audio": "core/view/audio"}
        self._reply(self.native, [target(n, dirs[n], claims[n]) for n in claims])

    def split(self, **kwargs):
        from vellum_closure import web_split
        kwargs.setdefault("entry_prefixes", ["demo/"])
        return web_split(self.source, self.build, "DemoUi", self.units, self.native, **kwargs)


class WebSplitTests(unittest.TestCase):
    def fixture(self, **kwargs):
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        return WebSplitFixture(Path(td.name), **kwargs)

    def targets_of(self, result):
        return {unit: {t["name"]: t["sources"] for t in manifest["targets"]}
                for unit, manifest in result["units"].items()}

    def test_a_source_the_native_configure_compiles_is_owned_by_that_target(self):
        result = self.fixture().split()
        self.assertEqual(self.targets_of(result), {
            "render-2d": {"pulp-render": ["core/render/src/loop.cpp", "core/render/src/surface.cpp"]},
            "view-core": {"pulp-view-core": ["core/view/src/view.cpp"]},
        })
        self.assertEqual(result["entry_sources"], ["demo/entry.cpp"])
        for manifest in result["units"].values():
            self.assertEqual(manifest["schema"], "pulp.vellum.closure.v2")
            self.assertNotIn("platform", manifest)

    def test_a_web_only_file_takes_the_directory_target_named_for_it(self):
        # loop.cpp is compiled by no native target; core/render holds
        # pulp-render and pulp-gpu-device, and the one named for the directory wins.
        result = self.fixture().split()
        self.assertIn("core/render/src/loop.cpp", self.targets_of(result)["render-2d"]["pulp-render"])
        self.assertNotIn("gpu-device", result["units"])

    def test_the_longest_directory_prefix_decides_a_web_only_file(self):
        from vellum_closure import web_source_owner
        dirs = {"pulp-render": "core/render", "pulp-view-core": "core/view", "pulp-deep": "core/view/src/deep"}
        self.assertEqual(web_source_owner("core/view/src/deep/x.cpp", {}, dirs, set(dirs)), ("unit", "pulp-deep"))
        self.assertEqual(web_source_owner("core/view/src/x.cpp", {}, dirs, set(dirs)), ("unit", "pulp-view-core"))
        self.assertEqual(web_source_owner("core/signal/x.cpp", {}, dirs, set(dirs))[0], "error")

    def test_only_the_directory_name_breaks_a_tie_between_unit_targets(self):
        from vellum_closure import web_directory_target, web_source_owner
        # Two unit targets share a directory and neither is named for it: an error.
        dirs = {"pulp-a": "core/shared", "pulp-b": "core/shared"}
        self.assertEqual(web_source_owner("core/shared/x.cpp", {}, dirs, set(dirs))[0], "error")
        self.assertIsNone(web_directory_target("core/shared", dirs))
        # One named for the directory wins; a second one named for it is still a tie.
        dirs = {"pulp-shared": "core/shared", "pulp-b": "core/shared"}
        self.assertEqual(web_source_owner("core/shared/x.cpp", {}, dirs, set(dirs)), ("unit", "pulp-shared"))
        self.assertIsNone(web_directory_target("core/shared", ["pulp-shared", "pulp-shared-core"]))
        # A directory only one unit target claims never consults the name.
        self.assertEqual(web_source_owner("core/solo/x.cpp", {}, {"pulp-other": "core/solo"}, {"pulp-other"}),
                         ("unit", "pulp-other"))
        self.assertEqual(web_directory_target("core/solo", ["pulp-other"]), "pulp-other")

    def test_a_file_two_unit_targets_claim_is_refused(self):
        fixture = self.fixture(extra_claims={"pulp-gpu-device": ["core/render/src/surface.cpp"]})
        with self.assertRaisesRegex(SystemExit, "claimed by two unit targets: pulp-gpu-device, pulp-render"):
            fixture.split()

    def test_a_pulp_kept_file_compiled_into_the_executable_is_refused(self):
        fixture = self.fixture(extra_sources=("core/view/audio/src/meter.cpp",))
        with self.assertRaisesRegex(SystemExit, "compiled by Pulp-kept target pulp-view-audio"):
            fixture.split()

    def test_a_named_kept_target_reports_its_files_without_exporting_them(self):
        fixture = self.fixture(extra_sources=("core/view/audio/src/meter.cpp",))
        result = fixture.split(kept_targets=["pulp-view-audio"])
        self.assertEqual(result["kept_sources"], [{"source": "core/view/audio/src/meter.cpp", "targets": ["pulp-view-audio"]}])
        exported = {s for targets in self.targets_of(result).values() for srcs in targets.values() for s in srcs}
        self.assertNotIn("core/view/audio/src/meter.cpp", exported)

    def test_a_source_outside_core_needs_an_entry_prefix(self):
        with self.assertRaisesRegex(SystemExit, "demo/entry.cpp is outside core/"):
            self.fixture().split(entry_prefixes=[])

    def test_only_an_executable_is_split(self):
        with self.assertRaisesRegex(SystemExit, "not an EXECUTABLE"):
            self.fixture(kind="STATIC_LIBRARY").split()

    def test_an_absent_executable_is_refused(self):
        from vellum_closure import web_split
        fixture = self.fixture()
        with self.assertRaisesRegex(SystemExit, "no target named Other"):
            web_split(fixture.source, fixture.build, "Other", fixture.units, fixture.native)

    def test_a_configure_without_an_emsdk_checkout_is_refused(self):
        fixture = self.fixture()
        shutil.rmtree(fixture.root / "emsdk/.git")
        with self.assertRaisesRegex(SystemExit, "recorded emsdk commit"):
            fixture.split()

    def test_the_configure_identity_names_the_architecture_and_the_emsdk(self):
        fixture = self.fixture()
        identity = fixture.split()["units"]["view-core"]["configure"]["identity"]
        self.assertEqual((identity["system"], identity["processor"]), ("Emscripten", "wasm32"))
        self.assertEqual(identity["emsdk"], {"version": "6.0.2", "commit": fixture.sdk_commit})

    def test_a_per_source_option_survives_into_the_manifest(self):
        result = self.fixture().split()
        self.assertEqual(result["units"]["render-2d"]["source_compile_options"], [
            {"source": "core/render/src/loop.cpp", "options": ["-fno-rtti"], "definitions": [], "include_dirs": []}])
        self.assertEqual(result["units"]["view-core"]["source_compile_options"], [])

    def test_link_exports_are_c_names_from_the_flags_and_the_sources_only(self):
        result = self.fixture().split()
        rows = result["units"]["view-core"]["link_exports"]
        self.assertEqual(
            [(r["name"], r["kind"], r["source"]) for r in rows],
            [("pulp_web_flash", "em_js", "core/view/src/view.cpp"),
             ("pulp_web_on_key", "exported_function", None),
             ("pulp_web_on_key", "keepalive", "core/view/src/view.cpp")])
        # An exported name no unit source defines (libc's malloc, a name nothing
        # defines, the entry's own function) is the entry's, never a unit's.
        self.assertEqual(result["entry_exports"], ["calls_it", "demo_init", "malloc", "never_defined"])
        for manifest in result["units"].values():
            self.assertFalse({"malloc", "never_defined", "free", "calls_it", "demo_init"} & {r["name"] for r in manifest["link_exports"]})

    def test_a_call_to_a_libc_function_is_not_a_definition(self):
        from vellum_closure import web_link_exports
        fixture = self.fixture()
        rows, entry = web_link_exports(fixture.source, {"core/view/src/view.cpp": "pulp-view-core"},
                                       "-sEXPORTED_FUNCTIONS=['_free']")
        self.assertEqual(entry, ["free"])
        self.assertNotIn("free", [r["name"] for r in rows.get("pulp-view-core", [])])

    def test_include_roots_no_unit_carries_are_dropped(self):
        result = self.fixture().split()
        self.assertEqual(result["dropped_include_dirs"], ["core/signal/include", "demo"])
        for manifest in result["units"].values():
            self.assertFalse([d for d in manifest["public_include_dirs"] if "signal" in d])

    def test_a_unit_links_the_units_and_libraries_its_sources_include(self):
        links = {t["name"]: t["link_targets"] for m in self.fixture().split()["units"].values() for t in m["targets"]}
        self.assertEqual(links["pulp-view-core"], ["pulp-render"])

    def test_the_manifest_is_byte_identical_when_run_twice(self):
        fixture = self.fixture()
        first = json.dumps(fixture.split()["units"], sort_keys=True)
        second = json.dumps(fixture.split()["units"], sort_keys=True)
        self.assertEqual(first, second)

    def test_the_command_needs_both_file_api_replies(self):
        from vellum_closure import cmd_web_manifest
        fixture = self.fixture()
        with tempfile.TemporaryDirectory() as td:
            for build, native in ((td, fixture.native), (fixture.build, td)):
                args = Namespace(source_root=str(fixture.source), build_dir=str(build), executable="DemoUi",
                                 unit_manifest=str(fixture.units), output_dir=td, ownership_build_dir=str(native),
                                 entry_prefix=None, kept_target=None)
                with self.assertRaisesRegex(SystemExit, "no CMake file-api reply"):
                    cmd_web_manifest(args)

    def test_the_command_writes_an_index_and_identical_bytes_on_a_second_run(self):
        from vellum_closure import cmd_web_manifest
        fixture = self.fixture()
        outputs = []
        for name in ("one", "two"):
            out = fixture.root / name
            with contextlib.redirect_stdout(io.StringIO()):
                cmd_web_manifest(Namespace(
                    source_root=str(fixture.source), build_dir=str(fixture.build), executable="DemoUi",
                    unit_manifest=str(fixture.units), output_dir=str(out),
                    ownership_build_dir=str(fixture.native), entry_prefix=["demo/"], kept_target=None))
            outputs.append({p.name: p.read_bytes() for p in out.iterdir()})
        self.assertEqual(outputs[0], outputs[1])
        index = json.loads(outputs[0]["web-split.json"])
        self.assertEqual(sorted(index["units"]), ["render-2d", "view-core"])
        import hashlib
        for row in index["units"].values():
            self.assertEqual(row["sha256"], hashlib.sha256(outputs[0][row["manifest"]]).hexdigest())

    def test_a_split_manifest_passes_the_shape_check_and_v1_cannot_carry_link_exports(self):
        from vellum_closure import closure_shape_violations
        manifest = self.fixture().split()["units"]["view-core"]
        self.assertEqual(closure_shape_violations(manifest), [])
        self.assertTrue(closure_shape_violations({**manifest, "schema": "pulp.vellum.closure.v1"}))
        self.assertTrue(closure_shape_violations({**manifest, "schema": "pulp.vellum.closure.v3"}))

    def test_link_export_rows_are_checked(self):
        from vellum_closure import link_export_violations
        good = [{"name": "a", "kind": "em_js", "source": "x.cpp"}, {"name": "b", "kind": "exported_function", "source": None}]
        self.assertEqual(link_export_violations(good), [])
        for bad in (
            [{"name": "_b", "kind": "exported_function", "source": None}],
            [{"name": "b", "kind": "exported_function", "source": "x.cpp"}],
            [{"name": "a", "kind": "em_js", "source": None}],
            [{"name": "a", "kind": "other", "source": "x.cpp"}],
            [{"name": "b", "kind": "exported_function", "source": None}, {"name": "a", "kind": "em_js", "source": "x.cpp"}],
            [good[0], good[0]],
            [{"name": "a", "kind": "em_js"}],
        ):
            with self.subTest(bad=bad):
                self.assertTrue(link_export_violations(bad))


class CxxCompilerOptionsTests(unittest.TestCase):
    """The compiler identity a configure records, read from CMakeCXXCompiler.cmake."""

    def record(self, compiler_id=None, simulate_id=None):
        from vellum_closure import configure_record
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        build = Path(td.name)
        if compiler_id is not None:
            directory = build / "CMakeFiles/3.30.0"
            directory.mkdir(parents=True)
            text = f'set(CMAKE_CXX_COMPILER_ID "{compiler_id}")\n'
            if simulate_id is not None:
                text += f'set(CMAKE_CXX_SIMULATE_ID "{simulate_id}")\n'
            (directory / "CMakeCXXCompiler.cmake").write_text(text, encoding="utf-8")
        return configure_record(build)

    def compiler(self, record):
        return {k: v for k, v in record["options"].items() if k in ("CMAKE_CXX_COMPILER_ID", "CMAKE_CXX_SIMULATE_ID", "MSVC")}

    def test_clang_is_not_msvc(self):
        self.assertEqual(self.compiler(self.record("AppleClang", "")),
                         {"CMAKE_CXX_COMPILER_ID": "AppleClang", "CMAKE_CXX_SIMULATE_ID": "", "MSVC": "0"})
        self.assertEqual(self.compiler(self.record("Clang"))["MSVC"], "0")

    def test_msvc_is_msvc(self):
        self.assertEqual(self.compiler(self.record("MSVC", "")),
                         {"CMAKE_CXX_COMPILER_ID": "MSVC", "CMAKE_CXX_SIMULATE_ID": "", "MSVC": "1"})

    def test_clang_cl_simulates_msvc(self):
        self.assertEqual(self.compiler(self.record("Clang", "MSVC")),
                         {"CMAKE_CXX_COMPILER_ID": "Clang", "CMAKE_CXX_SIMULATE_ID": "MSVC", "MSVC": "1"})

    def test_a_configure_with_no_detected_compiler_records_none(self):
        self.assertEqual(self.compiler(self.record()), {})

    def test_the_options_digest_follows_the_recorded_compiler(self):
        a, b = self.record("Clang", ""), self.record("Clang", "MSVC")
        self.assertNotEqual(a["options_sha256"], b["options_sha256"])
        from vellum_closure import configure_options_sha256
        self.assertEqual(b["options_sha256"], configure_options_sha256(b["options"]))

    def test_the_options_that_were_there_before_are_untouched(self):
        # Only the three compiler keys are new; with no compiler recorded the
        # record is exactly what it was, so its digest does not move.
        plain = self.record()
        self.assertEqual(set(plain["options"]), set())
        with_compiler = self.record("Clang", "")
        self.assertEqual({k for k in with_compiler["options"]} - {"CMAKE_CXX_COMPILER_ID", "CMAKE_CXX_SIMULATE_ID", "MSVC"}, set())


class EmsdkIdentityTests(unittest.TestCase):
    ROOT = "/opt/emsdk/upstream/emscripten"

    def probe(self, version="6.0.2", present=True):
        def read_text(path):
            if not present or not path.endswith("/emscripten-version.txt"):
                raise OSError(path)
            return f'"{version}"\n'
        return {"exists": lambda p: True, "read_text": read_text}

    def test_a_sysroot_header_is_owned_by_the_emscripten_release(self):
        from vellum_closure import system_identity
        row = system_identity(f"{self.ROOT}/cache/sysroot/include/emscripten/html5.h", self.probe())
        self.assertEqual(row["path"], "@system/emsdk/6.0.2/include/emscripten/html5.h")
        self.assertEqual((row["provider"], row["pin"]), ("emsdk", "6.0.2"))
        row = system_identity(f"{self.ROOT}/system/include/emscripten/em_js.h", self.probe())
        self.assertEqual(row["path"], "@system/emsdk/6.0.2/include/emscripten/em_js.h")

    def test_a_header_outside_an_emscripten_tree_has_no_identity(self):
        from vellum_closure import system_identity
        self.assertIsNone(system_identity("/tmp/other/cache/sysroot/include/x.h", self.probe()))
        self.assertIsNone(system_identity(f"{self.ROOT}/src/library.js", self.probe()))

    def test_a_tree_that_declares_no_release_has_no_identity(self):
        from vellum_closure import system_identity
        self.assertIsNone(system_identity(f"{self.ROOT}/cache/sysroot/include/x.h", self.probe(present=False)))
        self.assertIsNone(system_identity(f"{self.ROOT}/cache/sysroot/include/x.h", self.probe(version="latest")))

    def test_the_provider_is_one_the_closure_accepts(self):
        from vellum_closure import SYSTEM_PROVIDERS
        self.assertIn("emsdk", SYSTEM_PROVIDERS)



class HostAbsolutePathTests(unittest.TestCase):
    """A path outside the checkout is an external input on every host."""

    def test_posix_and_windows_absolute_paths_are_external(self):
        self.assertTrue(is_host_absolute("/home/runner/.cache/pulp/fetchcontent-src/brotli/c/common/constants.c"))
        self.assertTrue(is_host_absolute("C:/Users/runneradmin/AppData/Local/Pulp/fetchcontent-src/brotli-v1.2.1/c/common/constants.c"))
        self.assertTrue(is_host_absolute("d:/a/pulp/pulp/build/x.h"))

    def test_checkout_and_build_relative_paths_are_not(self):
        for path in ("core/canvas/src/canvas.cpp", "@build/core/view/gen.hpp", "@external/brotli/abc/c/x.c", "C/relative.c", "C:relative.c"):
            with self.subTest(path=path):
                self.assertFalse(is_host_absolute(path))


class PlatformManifestTests(unittest.TestCase):
    def manifest(self, source, build, sources, includes=(), portable=True, *, raw=False):
        from vellum_closure import cmd_manifest

        target = {"name": "unit", "type": "STATIC_LIBRARY",
                  "sources": [{"path": path} for path in sources],
                  "sourceGroups": [{"sourceIndexes": list(range(len(sources)))}],
                  "compileGroups": [{"includes": [{"path": path} for path in includes]}]}
        output = build / "unit.json"
        args = Namespace(source_root=str(source), build_dir=str(build), target=["unit"],
                         unit_manifest=None, unit=None, output=str(output), portable=portable, candidate_platform=None)
        with unittest.mock.patch("vellum_closure.ensure_codemodel_reply"), \
             unittest.mock.patch("vellum_closure.unit_header_manifests", return_value={}), \
             unittest.mock.patch("vellum_closure.codemodel", return_value=({"name": "Release"}, {"id": target})), \
             contextlib.redirect_stdout(io.StringIO()):
            cmd_manifest(args)
        return output.read_bytes() if raw else json.loads(output.read_text(encoding="utf-8"))

    def test_default_platform_manifest_matches_active_bytes(self):
        with tempfile.TemporaryDirectory() as td:
            source = Path(td).resolve()
            build = source / "build"
            build.mkdir()
            (source / "unit.cpp").write_text("int unit;\n", encoding="utf-8")
            payload = self.manifest(source, build, ["unit.cpp"], raw=True).replace(b"\r\n", b"\n")
            self.assertEqual(hashlib.sha256(payload).hexdigest(), "943ce30479126ff6850701eb9be8b31b806ee93a589749b4e1db6b4a77ebb41b")

    def test_platform_export_refuses_unproven_windows_cache_source(self):
        with tempfile.TemporaryDirectory() as td:
            source = Path(td)
            build = source / "build"
            build.mkdir()
            cache_file = "C:/fake/AppData/Local/Pulp/fetchcontent-src/brotli-v1.2.1/c/common/constants.c"
            with self.assertRaisesRegex(SystemExit, r"C:/fake/.+constants\.c"):
                self.manifest(source, build, [cache_file])
            self.assertFalse((build / "unit.json").exists())

    def test_platform_export_refuses_an_undeclared_native_source_root(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            source = root / "pulp"
            build = root / "build"
            source.mkdir()
            build.mkdir()
            outside = root / "undeclared.c"
            outside.write_text("int outside;\n", encoding="utf-8")
            with self.assertRaisesRegex(SystemExit, r"host path in path: .*undeclared\.c"):
                self.manifest(source, build, [str(outside)])
            self.assertFalse((build / "unit.json").exists())

    def test_platform_export_refuses_an_unpinned_fetchcontent_source(self):
        with tempfile.TemporaryDirectory() as td:
            source = Path(td)
            build = source / "build"
            bundled = build / "_deps/undeclared-src/dep.c"
            bundled.parent.mkdir(parents=True)
            bundled.write_text("int bundled;\n", encoding="utf-8")
            with self.assertRaisesRegex(SystemExit, r"unresolved external input: .*?/build/_deps/undeclared-src/dep\.c"):
                self.manifest(source, build, [str(bundled)])
            self.assertFalse((build / "unit.json").exists())

    def test_platform_export_records_pinned_sources_and_generated_includes_by_root(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            checkout, build, _ = ResolverTests.make_checkout(root, name="brotli")
            bundled = checkout / "common.c"
            bundled.write_text("int bundled;\n", encoding="utf-8")
            git(checkout, "add", "common.c")
            git(checkout, "commit", "-qm", "add source")
            head = git(checkout, "rev-parse", "HEAD")
            generated_include = root / "fc/sdl3-build/include-revision"
            generated_include.mkdir(parents=True)
            revision = generated_include / "SDL_revision.h"
            revision.write_text("#define SDL_REVISION 1\n", encoding="utf-8")
            cache = build / "CMakeCache.txt"
            with cache.open("a", encoding="utf-8") as f:
                f.write(f"FETCHCONTENT_BASE_DIR:PATH={root / 'fc'}\n")
            source = root / "pulp"
            source.mkdir()
            (source / "unit.cpp").write_text('#include "SDL_revision.h"\n', encoding="utf-8")
            remote = ResolverTests.SOURCE
            pins = {"brotli": {"source": remote, "pin": head},
                    "sdl3": {"source": remote, "pin": "b" * 40}}
            with unittest.mock.patch("vellum_closure.fetchcontent_pins", return_value=pins):
                manifest = self.manifest(source, build, ["unit.cpp", str(bundled)],
                                         [str(checkout), str(generated_include)])
            self.assertIsNone(manifest["source_root"])
            self.assertIsNone(manifest["build_dir"])
            self.assertEqual(manifest["source_roots"][""], "pulp-source")
            self.assertEqual(manifest["source_roots"]["@external/<dependency>/<pin>/"], "fetchcontent-source")
            self.assertEqual(manifest["targets"][0]["sources"], ["unit.cpp"])
            self.assertEqual(manifest["external_inputs"], [
                {"path": f"@external/brotli/{head}/common.c", "source": remote,
                 "pin": head, "sha256": hashlib.sha256(bundled.read_bytes()).hexdigest()}])
            self.assertIn(f"@external/brotli/{head}", manifest["targets"][0]["include_dirs"])
            self.assertIn("@build/_deps/sdl3-build/include-revision", manifest["targets"][0]["include_dirs"])
            self.assertEqual(manifest["generated_inputs"][0]["path"],
                             "@build/_deps/sdl3-build/include-revision/SDL_revision.h")
            self.assertEqual(manifest["generated_inputs"][0]["sha256"], hashlib.sha256(revision.read_bytes()).hexdigest())
            self.assertEqual(manifest["generated_inputs"][0]["producer_dependency"]["name"], "sdl3")

    def test_generated_input_with_different_bytes_in_two_fetchcontent_bases_is_refused(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            checkout, build, _ = ResolverTests.make_checkout(root, name="brotli")
            configured = root / "fc/sdl3-build/include-revision"
            default = build / "_deps/sdl3-build/include-revision"
            for directory, text in ((configured, "#define SDL_REVISION 1\n"), (default, "#define SDL_REVISION 2\n")):
                directory.mkdir(parents=True)
                (directory / "SDL_revision.h").write_text(text, encoding="utf-8")
            with (build / "CMakeCache.txt").open("a", encoding="utf-8") as f:
                f.write(f"FETCHCONTENT_BASE_DIR:PATH={root / 'fc'}\n")
            source = root / "pulp"
            source.mkdir()
            (source / "unit.cpp").write_text('#include "SDL_revision.h"\n', encoding="utf-8")
            remote = ResolverTests.SOURCE
            pins = {"brotli": {"source": remote, "pin": "a" * 40}, "sdl3": {"source": remote, "pin": "b" * 40}}
            with unittest.mock.patch("vellum_closure.fetchcontent_pins", return_value=pins):
                with self.assertRaisesRegex(SystemExit, r"both the configured FetchContent base and the build tree"):
                    self.manifest(source, build, ["unit.cpp"], [str(default)])
                (default / "SDL_revision.h").write_text("#define SDL_REVISION 1\n", encoding="utf-8")
                self.manifest(source, build, ["unit.cpp"], [str(default)])

    def test_platform_export_records_fetchcontent_base_inside_source_tree(self):
        with tempfile.TemporaryDirectory() as td:
            source = Path(td).resolve()
            checkout, build, pin = ResolverTests.make_checkout(source, name="brotli")
            base = source / "cache"
            checkout = checkout.rename(base / "brotli-src")
            (build / "CMakeCache.txt").write_text(f"FETCHCONTENT_BASE_DIR:PATH={base}\n", encoding="utf-8")
            (source / "unit.cpp").write_text('#include "a.h"\n', encoding="utf-8")
            dep_source = checkout / "include/a.h"
            dep_include = checkout / "include"
            remote = ResolverTests.SOURCE
            pins = {"brotli": {"source": remote, "pin": pin}}
            with unittest.mock.patch("vellum_closure.fetchcontent_pins", return_value=pins):
                manifest = self.manifest(source, build, ["unit.cpp", str(dep_source)], [str(dep_include)])
                self.assertEqual(manifest["files"], ["unit.cpp"])
                self.assertEqual(manifest["targets"][0]["sources"], ["unit.cpp"])
                include = f"@external/brotli/{pin}/include"
                self.assertEqual(manifest["targets"][0]["include_dirs"], [include])
                self.assertEqual(manifest["public_include_dirs"], [include])
                self.assertEqual(manifest["external_inputs"], [
                    {"path": f"{include}/a.h", "source": remote, "pin": pin,
                     "sha256": hashlib.sha256(dep_source.read_bytes()).hexdigest()}])
                dep_source.write_text("int modified;\n", encoding="utf-8")
                with self.assertRaisesRegex(SystemExit, r"unresolved external input: .*brotli-src/include/a\.h"):
                    self.manifest(source, build, ["unit.cpp", str(dep_source)], [str(dep_include)])

    def test_darwin_manifest_retains_existing_source_spelling(self):
        with tempfile.TemporaryDirectory() as td:
            source = Path(td).resolve()
            build = source / "build"
            system = build / "CMakeFiles/fixture/CMakeSystem.cmake"
            system.parent.mkdir(parents=True)
            system.write_text('set(CMAKE_SYSTEM_NAME "Darwin")\nset(CMAKE_SYSTEM_PROCESSOR "arm64")\n', encoding="utf-8")
            generated = "@build/core/view/web_compat_preludes_gen.cpp"
            manifest = self.manifest(source, build, ["core/view/platform/mac/window_host_mac.mm",
                                                     str(build / generated.removeprefix("@build/"))], portable=False)
            self.assertEqual(manifest["targets"][0]["sources"], [generated, "core/view/platform/mac/window_host_mac.mm"])
            self.assertEqual(manifest["configure"]["identity"]["system"], "Darwin")
            self.assertEqual(manifest["configure"]["identity"]["processor"], "arm64")
            self.assertEqual(manifest["source_root"], str(source))
            self.assertEqual(manifest["build_dir"], str(build))
            self.assertNotIn("source_roots", manifest)


class WindowsArm64ConfigureTests(unittest.TestCase):
    def test_export_requires_native_arm64_compiler_and_gpu_skia(self):
        from vellum_closure import configure_record, windows_arm64_platform_violations

        for generator, compiler, gpu, skia, valid in (
            ("ARM64", "ARM64", "ON", "1", True),
            ("ARM64", "ARM64EC", "ON", "1", False),
            ("ARM64", "x64", "ON", "1", False),
            ("ARM64", "", "ON", "1", False),
            ("x64", "ARM64", "ON", "1", False),
            ("", "ARM64", "ON", "1", False),
            ("ARM64", "ARM64", "OFF", "1", False),
            ("ARM64", "ARM64", "ON", "0", False),
        ):
            with self.subTest(generator=generator, compiler=compiler, gpu=gpu, skia=skia), \
                    tempfile.TemporaryDirectory() as tmp:
                build = Path(tmp)
                (build / "CMakeCache.txt").write_text(
                    f"CMAKE_GENERATOR_PLATFORM:INTERNAL={generator}\n"
                    f"PULP_ENABLE_GPU:BOOL={gpu}\nPULP_HAS_SKIA:INTERNAL={skia}\n", encoding="utf-8",
                )
                cmake_files = build / "CMakeFiles/4.4.3"
                cmake_files.mkdir(parents=True)
                (cmake_files / "CMakeSystem.cmake").write_text(
                    'set(CMAKE_SYSTEM_NAME "Windows")\nset(CMAKE_SYSTEM_PROCESSOR "AMD64")\n', encoding="utf-8",
                )
                (cmake_files / "CMakeCXXCompiler.cmake").write_text(
                    'set(CMAKE_CXX_COMPILER_ID "MSVC")\n'
                    f'set(CMAKE_CXX_COMPILER_ARCHITECTURE_ID "{compiler}")\n', encoding="utf-8",
                )
                configure = configure_record(build)
                self.assertEqual(not windows_arm64_platform_violations({"configure": configure}), valid)
                if valid:
                    self.assertEqual(configure["identity"]["processor"], "arm64")


class ExportMetadataTests(unittest.TestCase):
    SHA = "a" * 40
    ENV = {"GITHUB_SHA": SHA, "ImageVersion": "20261111.196.1", "ImageOS": "ubuntu26"}
    OS_RELEASE = 'NAME="Ubuntu"\nID=ubuntu\nVERSION_ID="26.04"\n'

    def meta(self, env=None, **kwargs):
        return export_metadata(self.ENV if env is None else env, "linux-x64",
                               "skia-build-linux-x64-gpu-release.zip",
                               os_release=kwargs.pop("os_release", self.OS_RELEASE), **kwargs)

    def test_default_export_metadata_matches_active_bytes(self):
        with tempfile.TemporaryDirectory() as td:
            output = Path(td) / "export.json"
            subprocess.run(
                [os.sys.executable, str(REPO_ROOT / "tools/scripts/vellum_closure.py"), "export-meta",
                 "--platform", "linux-x64", "--renderer-asset", "skia-build-linux-x64-gpu-release.zip",
                 "--image-name", "ubuntu-26.04", "--output", str(output)],
                env={**os.environ, **self.ENV}, check=True, capture_output=True,
            )
            self.assertEqual(hashlib.sha256(output.read_bytes().replace(b"\r\n", b"\n")).hexdigest(),
                             "aef8ac53793b59f2ace9c7103e049a92832d162dcb213432a97d0cfc994486ac")

    def test_candidate_export_meta_platform_matches_darwin_artifact_key(self):
        from fetch_skia_for_release import CANDIDATE_ASSET_SHA256, CANDIDATE_EXPORT_KEYS

        with tempfile.TemporaryDirectory() as td:
            output = Path(td) / "export.json"
            head = "a" * 40
            record = (REPO_ROOT / "tools/deps/render-toolchain-candidate.json").read_bytes()
            args = Namespace(platform="darwin-arm64", renderer_asset="skia-build-mac-universal-gpu-release.zip",
                             image_name="macos-26", output=str(output), candidate_m161=True,
                             gpu_runtime_commit="9b6edb5fb2fef91e6a999d674b03a6bbf9404835")
            cwd = Path.cwd()
            try:
                os.chdir(REPO_ROOT)
                with unittest.mock.patch.dict(os.environ, {"GITHUB_SHA": head, "ImageVersion": "20261220.1.0",
                                                           "ImageOS": "macos26"}, clear=False), \
                     unittest.mock.patch.object(vellum_closure.subprocess, "check_output",
                                                side_effect=[head, record]), \
                     unittest.mock.patch.object(vellum_closure.subprocess, "run",
                                                return_value=Namespace(returncode=0)):
                    self.assertEqual(vellum_closure.cmd_export_meta(args), 0)
            finally:
                os.chdir(cwd)
            document = json.loads(output.read_text(encoding="utf-8"))
            self.assertEqual(document["platform"], CANDIDATE_EXPORT_KEYS["darwin-arm64"])
            self.assertEqual(f"vellum-closure-{document['platform']}",
                             "vellum-closure-macos-arm64")
            self.assertEqual(document["candidate_toolchain"]["renderer_asset_sha256"],
                             CANDIDATE_ASSET_SHA256["mac-arm64"])

    def test_candidate_export_meta_accepts_only_the_staged_gpu_runtime_pins(self):
        from fetch_skia_for_release import CANDIDATE_RECORD
        from prepare_vellum_gpu_runtime import PINNED_FILES, stage_pins

        commit, version = "c" * 40, "9.8.7"
        cwd = Path.cwd()
        with tempfile.TemporaryDirectory() as td:
            tree, output = Path(td) / "tree", Path(td) / "export.json"
            for name in (*PINNED_FILES, CANDIDATE_RECORD):
                (tree / name).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(REPO_ROOT / name, tree / name)
            (tree / "other.txt").write_text("committed\n", encoding="utf-8")
            git = ["git", "-C", str(tree), "-c", "user.name=t", "-c", "user.email=t@example.com",
                   "-c", "core.autocrlf=false", "-c", "commit.gpgSign=false", "-c", "gc.auto=0"]
            for command in (["init", "-q"], ["add", "-A"], ["commit", "-qm", "fixture"]):
                subprocess.run([*git, *command], check=True)
            head = subprocess.check_output([*git, "rev-parse", "HEAD"], text=True, encoding="ascii").strip()

            def export(named=commit, staged_version=version):
                args = Namespace(platform="darwin-arm64",
                                 renderer_asset="skia-build-mac-universal-gpu-release.zip",
                                 image_name="macos-15", output=str(output), candidate_m161=True,
                                 gpu_runtime_commit=named)
                env = {"GITHUB_SHA": head, "ImageVersion": "20261220.1.0",
                       "GPU_RUNTIME_VERSION": staged_version}
                with unittest.mock.patch.dict(os.environ, env):
                    return vellum_closure.cmd_export_meta(args)

            def refused(**kwargs):
                with self.assertRaisesRegex(SystemExit, "tracked tree at GITHUB_SHA"):
                    export(**kwargs)

            try:
                os.chdir(tree)
                self.assertEqual(export(), 0)
                stage_pins(tree, commit, version)
                self.assertEqual(export(), 0)
                self.assertEqual(json.loads(output.read_text(encoding="utf-8"))["gpu_runtime_commit"], commit)
                refused(named="d" * 40)
                refused(staged_version="9.8.6")
                refused(staged_version="")

                (tree / "other.txt").write_text("edited\n", encoding="utf-8")
                refused()
                (tree / "other.txt").write_text("committed\n", encoding="utf-8")
                self.assertEqual(export(), 0)

                lock = tree / "pulp.lock"
                lock.write_bytes(lock.read_bytes() + b"\n")
                refused()
            finally:
                os.chdir(cwd)

    def test_candidate_export_meta_accepts_both_simulator_selectors(self):
        with tempfile.TemporaryDirectory() as td:
            head = "a" * 40
            record = (REPO_ROOT / "tools/deps/render-toolchain-candidate.json").read_bytes()
            cwd = Path.cwd()
            try:
                os.chdir(REPO_ROOT)
                for selector in ("ios-simulator-arm64", "ios-simulator-arm64-x86_64"):
                    output = Path(td) / "export.json"
                    args = Namespace(platform=selector, renderer_asset="skia-build-ios-simulator-arm64-x86_64-gpu-release.zip",
                                     image_name="macos-26", output=str(output), candidate_m161=True,
                             gpu_runtime_commit="9b6edb5fb2fef91e6a999d674b03a6bbf9404835")
                    with self.subTest(selector=selector), unittest.mock.patch.dict(os.environ, {"GITHUB_SHA": head, "ImageVersion": "20261220.1.0"}), \
                         unittest.mock.patch.object(vellum_closure.subprocess, "check_output", side_effect=[head, record]), \
                         unittest.mock.patch.object(vellum_closure.subprocess, "run", return_value=Namespace(returncode=0)):
                        self.assertEqual(vellum_closure.cmd_export_meta(args), 0)
                        self.assertEqual(json.loads(output.read_text(encoding="utf-8"))["platform"], "ios-simulator-arm64")
            finally:
                os.chdir(cwd)

    def test_a_hosted_image_is_recorded_with_its_os_and_version(self):
        document = self.meta()
        self.assertEqual(document["runner_image"], {"name": "ubuntu-26.04", "version": "20261111.196.1"})
        self.assertEqual(document["image_os"], "ubuntu26")
        self.assertEqual(document["pulp_sha"], self.SHA)

    def test_an_empty_or_missing_image_version_fails_closed(self):
        for label, env in (
            ("missing", {k: v for k, v in self.ENV.items() if k != "ImageVersion"}),
            ("empty", {**self.ENV, "ImageVersion": ""}),
            ("blank", {**self.ENV, "ImageVersion": "  "}),
            ("placeholder", {**self.ENV, "ImageVersion": "unknown"}),
        ):
            with self.subTest(version=label), self.assertRaises(SystemExit) as raised:
                self.meta(env)
            self.assertIn("ImageVersion", str(raised.exception))

    def test_an_image_without_a_name_fails_closed(self):
        with self.assertRaises(SystemExit):
            self.meta(os_release="NAME=x\n")
        with self.assertRaises(SystemExit):
            self.meta(os_release=self.OS_RELEASE, image_name_input="unknown")
        # Control: an explicit name stands in for an os-release that gives none.
        self.assertEqual(self.meta(os_release="", image_name_input="macos-15")["runner_image"]["name"], "macos-15")

    def test_a_windows_environment_with_upper_cased_names_is_read(self):
        # Python on Windows upper-cases os.environ keys, so a hosted Windows
        # runner's ImageVersion arrives as IMAGEVERSION.
        env = {"GITHUB_SHA": self.SHA, "IMAGEVERSION": "20261116.1.0", "IMAGEOS": "win22"}
        document = self.meta(env, os_release="", image_name_input="windows-2022")
        self.assertEqual(document["runner_image"], {"name": "windows-2022", "version": "20261116.1.0"})
        self.assertEqual(document["image_os"], "win22")

    def test_a_missing_os_is_not_required_but_is_not_invented(self):
        env = {k: v for k, v in self.ENV.items() if k != "ImageOS"}
        self.assertNotIn("image_os", self.meta(env))

    def test_a_bad_commit_or_platform_is_refused(self):
        with self.assertRaises(SystemExit):
            self.meta({**self.ENV, "GITHUB_SHA": "main"})
        with self.assertRaises(SystemExit):
            export_metadata(self.ENV, "Linux x64", "a.zip", os_release=self.OS_RELEASE)

    def test_os_release_names_the_image(self):
        self.assertEqual(os_release_image_name(self.OS_RELEASE), "ubuntu-26.04")
        self.assertEqual(os_release_image_name("ID=ubuntu\n"), "")

    def test_android_metadata_records_the_pinned_ndk_and_api(self):
        env = {**self.ENV, "ANDROID_NDK_REVISION": "30.0.14904198", "ANDROID_API_LEVEL": "26"}
        document = export_metadata(env, "android-arm64-v8a", "skia-build-android-arm64-v8a-gpu-release.zip",
                                   os_release=self.OS_RELEASE)
        self.assertEqual(document["android"], {"ndk_revision": "30.0.14904198", "api_level": "26"})
        with self.assertRaisesRegex(SystemExit, "metadata"):
            export_metadata(self.ENV, "android-arm64-v8a", "asset.zip", os_release=self.OS_RELEASE)


def _git_sha256_blob(data: bytes) -> str:
    """The blob ID a real SHA-256 Git repository assigns to ``data``."""
    with tempfile.TemporaryDirectory() as temporary:
        subprocess.run(
            ["git", "init", "-q", "--object-format=sha256", temporary], check=True
        )
        return subprocess.run(
            ["git", "hash-object", "--stdin"], cwd=temporary, input=data,
            check=True, capture_output=True,
        ).stdout.decode().strip()


class Sha256BlobTests(unittest.TestCase):
    def test_git_blob_id_follows_the_object_format_of_the_expected_id(self):
        from vellum_closure import git_blob_id
        data = b"patch set\n"
        sha256_id = _git_sha256_blob(data)
        self.assertEqual(len(sha256_id), 64)
        self.assertEqual(git_blob_id(data, sha256_id), sha256_id)
        self.assertEqual(len(git_blob_id(data)), 40)
        self.assertEqual(len(git_blob_id(data, "0" * 40)), 40)



class WgslShaderClosureTests(unittest.TestCase):
    """A PULP_ENABLE_SCENE3D=ON configure embeds renderer3d's WGSL shader into pulp-render."""

    HEADER = "@build/core/render/pulp_wgsl/pulp-render/renderer3d_scene_wgsl.hpp"
    STAMP = "core/render/pulp_wgsl/pulp-render/renderer3d_scene_wgsl.validated"
    SHADER = "core/render/shaders/renderer3d_scene.wgsl"

    def test_embedded_header_names_its_generator(self):
        from vellum_closure import generated_producers
        self.assertEqual(generated_producers(self.HEADER, REPO_ROOT),
                         ["tools/cmake/PulpWgslShaders.cmake", "tools/cmake/scripts/embed_wgsl.py", self.SHADER])
        self.assertIsNone(generated_producers(
            "@build/core/render/pulp_wgsl/pulp-render/unknown_wgsl.hpp", REPO_ROOT))

    def test_embedded_header_digest_is_the_embed_scripts_output(self):
        from vellum_closure import generated_digest
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "renderer3d_scene_wgsl.hpp"
            subprocess.run(["python3", str(REPO_ROOT / "tools/cmake/scripts/embed_wgsl.py"),
                            "--src", str(REPO_ROOT / self.SHADER), "--out", str(out),
                            "--namespace", "pulp::render::shaders", "--var", "renderer3d_scene_wgsl"], check=True)
            expected = hashlib.sha256(out.read_bytes()).hexdigest()
        self.assertEqual(generated_digest(self.HEADER, Path("unbuilt"), REPO_ROOT), {"sha256": expected})

    def test_validator_and_its_stamp_are_not_closure_inputs(self):
        from vellum_closure import target_manifest
        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            (build / "vellum-unit-headers.txt").write_text("", encoding="utf-8")
            render = {"name": "pulp-render", "type": "STATIC_LIBRARY",
                      "sources": [{"path": str(build / self.STAMP)}], "sourceGroups": [{"sourceIndexes": [0]}],
                      "compileGroups": [], "dependencies": [{"id": "validate"}, {"id": "device"}]}
            validate = {"name": "pulp-wgsl-validate", "type": "EXECUTABLE", "sources": [], "sourceGroups": [],
                        "compileGroups": [], "dependencies": []}
            device = {"name": "pulp-gpu-device", "type": "STATIC_LIBRARY", "sources": [], "sourceGroups": [],
                      "compileGroups": [], "dependencies": []}
            targets = {"render": render, "validate": validate, "device": device}
            with unittest.mock.patch("vellum_closure.codemodel", return_value=({"name": "Release"}, targets)):
                manifest = target_manifest(REPO_ROOT, build, ["pulp-render"])
        self.assertEqual(manifest["targets"][0]["link_targets"], ["pulp-gpu-device"])
        self.assertNotIn("pulp-wgsl-validate", manifest["transitive_link_targets"])
        self.assertEqual([row["path"] for row in manifest["generated_inputs"]
                          if row["path"].endswith(".validated")], [])


class GeneratorUtilityTargetTests(unittest.TestCase):
    def manifest(self, extra_dependency):
        from vellum_closure import target_manifest
        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            (build / "vellum-unit-headers.txt").write_text("", encoding="utf-8")
            targets = {
                "rt-id": {"name": "pulp-runtime", "type": "STATIC_LIBRARY", "sources": [],
                          "sourceGroups": [], "compileGroups": [], "dependencies": []},
                "zc-id": {"name": "ZERO_CHECK", "type": "UTILITY", "sources": [],
                          "sourceGroups": [], "compileGroups": [], "dependencies": []},
                "ev-id": {"name": "pulp-events", "type": "STATIC_LIBRARY", "sources": [],
                          "sourceGroups": [], "compileGroups": [],
                          "dependencies": [{"id": "rt-id"}, {"id": "zc-id"}] + extra_dependency},
            }
            with unittest.mock.patch("vellum_closure.codemodel", return_value=({"name": "Release"}, targets)):
                return target_manifest(REPO_ROOT, build, ["pulp-events"])

    def test_generator_utility_targets_are_not_link_targets(self):
        manifest = self.manifest([{"id": "all-id"}])
        link_targets = manifest["targets"][0]["link_targets"]
        self.assertEqual(link_targets, ["all-id", "pulp-runtime"])
        self.assertNotIn("ZERO_CHECK", link_targets)
        self.assertNotIn("ZERO_CHECK", manifest.get("transitive_link_targets", []))

    def test_a_real_target_that_is_not_a_generator_utility_stays(self):
        manifest = self.manifest([])
        self.assertEqual(manifest["targets"][0]["link_targets"], ["pulp-runtime"])


class SourcesVellumAlreadyHasTests(unittest.TestCase):
    """Only one file is left out of a closure: the one Vellum has its own copy of."""

    TARGET = "pulp-windows-std-exceptions"
    SOURCE = "tools/cmake/windows_std_exceptions.cpp"

    def violations(self, name, sources):
        from vellum_closure import (
            export_unmirrored_links, target_manifest, unit_layer_violations, unit_manifest_layout,
            unmirrored_link_violations,
        )
        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            (build / "vellum-unit-headers.txt").write_text("", encoding="utf-8")
            targets = {
                "canvas": {"name": "pulp-canvas", "type": "STATIC_LIBRARY", "sources": [], "sourceGroups": [],
                           "compileGroups": [], "dependencies": [{"id": "linked"}]},
                "linked": {"name": name, "type": "OBJECT_LIBRARY", "sources": [{"path": path} for path in sources],
                           "sourceGroups": [{"sourceIndexes": list(range(len(sources)))}],
                           "compileGroups": [], "dependencies": []},
            }
            with unittest.mock.patch("vellum_closure.codemodel", return_value=({"name": "Release"}, targets)):
                manifest = target_manifest(REPO_ROOT, build, ["pulp-canvas"])
        self.assertNotIn(self.SOURCE, manifest["files"])
        layout = unit_manifest_layout(REPO_ROOT / "tools/scripts/vellum_d3_units.json")
        mirrored, _found = unit_layer_violations(manifest, layout)
        return unmirrored_link_violations(manifest, mirrored, None, set()), export_unmirrored_links([manifest])

    def test_the_file_is_left_out_and_nothing_else(self):
        from vellum_closure import SOURCES_VELLUM_ALREADY_HAS
        # Another entry needs the same reason: Vellum maintains its own copy.
        self.assertEqual(SOURCES_VELLUM_ALREADY_HAS, {self.TARGET: (self.SOURCE,)})
        self.assertEqual(self.violations(self.TARGET, [self.SOURCE]), ([], []))
        for name, sources in (
                (self.TARGET, [self.SOURCE, "core/canvas/src/bundled_fonts.cpp"]),
                (self.TARGET, ["core/canvas/src/bundled_fonts.cpp"]),
                (self.TARGET, []),
                ("pulp-other", [self.SOURCE])):
            with self.subTest(name=name, sources=sources):
                self.assertEqual(self.violations(name, sources),
                                 ([f"unmirrored Pulp target pulp-canvas -> {name}"], [name]))

    def test_the_file_is_the_same_as_vellums(self):
        # Vellum pins the same digest for gpu-runtime/src/windows_std_exceptions.cpp.
        data = (REPO_ROOT / self.SOURCE).read_bytes().replace(b"\r\n", b"\n")
        self.assertEqual(
            hashlib.sha256(data).hexdigest(), "f2dd709d4f6a86b98120daf7a4f3a42cad108d3d92653012cfd961abd4b96ca5",
            "Vellum has the same file at gpu-runtime/src/windows_std_exceptions.cpp. Make the same change there and "
            "update the digest in both repositories. Both files go when "
            "https://github.com/Generous-Corp/vellum/issues/1568 is done.")


if __name__ == "__main__":
    unittest.main()
