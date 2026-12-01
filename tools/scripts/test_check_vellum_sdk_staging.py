#!/usr/bin/env python3
import hashlib
import json
import os
import re
import tarfile
import tempfile
import unittest
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).parent))
import check_vellum_sdk_staging as checker

REPO = Path(__file__).resolve().parents[2]
WORKFLOW = (REPO / ".github/workflows/release-cli.yml").read_text(encoding="utf-8")


class CheckVellumSdkStagingTests(unittest.TestCase):
    def make_prefix(self) -> Path:
        root = Path(self.tmp.name)
        (root / "include/pulp/vellum").mkdir(parents=True)
        (root / "include/pulp/vellum/editor.hpp").write_text("#pragma once\n", encoding="utf-8")
        (root / "lib").mkdir()
        (root / "lib/libpulp-vellum.a").write_bytes(b"archive")
        targets = root / "lib/cmake/Pulp/PulpTargets.cmake"
        targets.parent.mkdir(parents=True)
        targets.write_text("add_library(Pulp::vellum STATIC IMPORTED)\n", encoding="utf-8")
        package = root / "share/pulp/vellum-sdk/0.2.2/sdk/lib/cmake/Vellum/VellumConfig.cmake"
        package.parent.mkdir(parents=True)
        package.write_text("# Vellum package\n", encoding="utf-8")
        return root

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_required_surface_passes(self) -> None:
        self.assertEqual(checker.check(self.make_prefix()), [])

    def test_missing_header_fails(self) -> None:
        prefix = self.make_prefix()
        (prefix / "include/pulp/vellum/editor.hpp").unlink()
        self.assertIn("include/pulp/vellum/editor.hpp is missing", checker.check(prefix))

    def test_empty_header_directory_fails(self) -> None:
        prefix = self.make_prefix()
        for path in (prefix / "include/pulp/vellum").iterdir():
            path.unlink()
        self.assertIn("include/pulp/vellum/editor.hpp is missing", checker.check(prefix))

    def test_missing_library_fails(self) -> None:
        prefix = self.make_prefix()
        (prefix / "lib/libpulp-vellum.a").unlink()
        self.assertIn("lib/libpulp-vellum.a is missing", checker.check(prefix))

    def test_placeholder_library_name_fails(self) -> None:
        prefix = self.make_prefix()
        (prefix / "lib/libpulp-vellum.a").unlink()
        (prefix / "lib/libpulp-vellum.txt").write_text("not a library", encoding="utf-8")
        self.assertIn("lib/libpulp-vellum.a is missing", checker.check(prefix))

    def test_missing_staged_vellum_package_fails(self) -> None:
        prefix = self.make_prefix()
        next((prefix / "share/pulp/vellum-sdk").rglob("VellumConfig.cmake")).unlink()
        self.assertIn(
            "share/pulp/vellum-sdk/<version>/sdk has no VellumConfig.cmake package",
            checker.check(prefix),
        )

    def test_misplaced_vellum_package_fails(self) -> None:
        prefix = self.make_prefix()
        sdk = next((prefix / "share/pulp/vellum-sdk").glob("*/sdk"))
        next(sdk.rglob("VellumConfig.cmake")).unlink()
        misplaced = sdk / "metadata/VellumConfig.cmake"
        misplaced.parent.mkdir(parents=True)
        misplaced.write_text("# not on the CMake search path\n", encoding="utf-8")
        self.assertIn(
            "share/pulp/vellum-sdk/<version>/sdk has no VellumConfig.cmake package",
            checker.check(prefix),
        )

    # A Vellum-mode SDK (PULP_SDK_UI_FROM_VELLUM ON) is released only with the
    # verified pinned Vellum.
    DIGEST = "16ccadc10cb464a573e518de7406571da9b46e5cea731dc1c8f3899dd0d47b0a"

    def make_mode_prefix(self, record: dict | None) -> tuple[Path, Path]:
        prefix = self.make_prefix()
        config = prefix / "lib/cmake/Pulp/PulpConfig.cmake"
        config.write_text('set(PULP_SDK_UI_FROM_VELLUM "ON")\n', encoding="utf-8")
        if record is not None:
            path = prefix / "share/pulp/vellum-sdk/0.2.2/pulp-vellum-provenance.json"
            path.write_text(json.dumps(record), encoding="utf-8")
        lock = Path(self.tmp.name) / "pulp.lock"
        lock.write_text(json.dumps({"vellum": {"tag": "v0.2.2", "sdk_digest": self.DIGEST,
                                               "sdk_url": "https://example.invalid/v.tar.gz"}}),
                        encoding="utf-8")
        return prefix, lock

    def pinned(self, **changes) -> dict:
        record = {"schema": "pulp.vellum-sdk-provenance.v1", "version": "0.2.2",
                  "source": "pinned-release", "tag": "v0.2.2", "archive_sha256": self.DIGEST,
                  "bundled": ".", "verified": True}
        record.update(changes)
        return record

    def gate(self, prefix: Path, lock: Path) -> list[str]:
        return checker.provenance_errors(prefix, lock) if checker.ui_from_vellum(prefix) else []

    def test_release_accepts_the_verified_pinned_vellum(self) -> None:
        self.assertEqual(self.gate(*self.make_mode_prefix(self.pinned())), [])

    def test_release_refuses_a_local_vellum(self) -> None:
        record = {"schema": "pulp.vellum-sdk-provenance.v1", "version": "0.2.2",
                  "source": "local", "vellum_sdk": "/Users/dev/vellum/sdk", "verified": False,
                  "reason": "not staged by bundle_vellum_sdk.py"}
        errors = self.gate(*self.make_mode_prefix(record))
        self.assertTrue(any("'local'" in e and "not staged" in e for e in errors), errors)

    def test_release_refuses_another_release(self) -> None:
        errors = self.gate(*self.make_mode_prefix(self.pinned(source="release")))
        self.assertTrue(any("'release'" in e for e in errors), errors)

    def test_release_refuses_an_unverified_pinned_claim(self) -> None:
        errors = self.gate(*self.make_mode_prefix(self.pinned(verified=False)))
        self.assertTrue(any("verified=False" in e for e in errors), errors)

    def test_release_refuses_a_digest_other_than_the_lock(self) -> None:
        errors = self.gate(*self.make_mode_prefix(self.pinned(archive_sha256="0" * 64)))
        self.assertTrue(any("not pulp.lock's" in e for e in errors), errors)

    def test_release_refuses_another_tag(self) -> None:
        errors = self.gate(*self.make_mode_prefix(self.pinned(tag="v0.2.1", version="0.2.2")))
        self.assertTrue(any("not pulp.lock's v0.2.2" in e for e in errors), errors)

    def test_release_refuses_a_missing_record(self) -> None:
        errors = self.gate(*self.make_mode_prefix(None))
        self.assertTrue(any("pulp-vellum-provenance.json is missing" in e for e in errors), errors)

    def test_an_sdk_with_pulps_own_ui_needs_no_record(self) -> None:
        prefix = self.make_prefix()
        self.assertFalse(checker.ui_from_vellum(prefix))

    # The gate re-derives the bundled tree from pulp.lock's pinned archive.
    def make_archived_mode_prefix(self) -> tuple[Path, Path, Path]:
        prefix, lock = self.make_mode_prefix(None)
        sdk = prefix / "share/pulp/vellum-sdk/0.2.2/sdk"
        (sdk / "bin").mkdir()
        host = sdk / "bin/vellum-app-host"
        host.write_bytes(b"host")
        host.chmod(0o755)
        (sdk / "lib/libvellum.1.dylib").write_bytes(b"dylib")
        (sdk / "lib/libvellum.1.dylib").chmod(0o644)
        os.symlink("libvellum.1.dylib", sdk / "lib/libvellum.dylib")
        (sdk / "lib/cmake/Vellum/VellumConfig.cmake").chmod(0o644)
        # The Vellum CLI beside sdk/, as a release archive carries it.
        cli = sdk.parent / "vellum_cli.py"
        cli.write_text("print('vellum')\n", encoding="utf-8")
        cli.chmod(0o644)
        archive = Path(self.tmp.name) / "vellum-sdk.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            tar.add(sdk, arcname="sdk")
            tar.add(cli, arcname="vellum_cli.py")
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        lock.write_text(json.dumps({"vellum": {"tag": "v0.2.2", "sdk_digest": digest,
                                               "sdk_url": "https://example.invalid/v.tar.gz"}}),
                        encoding="utf-8")
        record = self.pinned(archive_sha256=digest)
        (prefix / "share/pulp/vellum-sdk/0.2.2/pulp-vellum-provenance.json").write_text(
            json.dumps(record), encoding="utf-8")
        return prefix, lock, archive

    def test_release_accepts_a_bundle_identical_to_the_pinned_archive(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        self.assertEqual(checker.provenance_errors(prefix, lock), [])
        self.assertEqual(checker.bundled_tree_errors(prefix, lock, archive), [])

    def test_release_requires_the_pinned_archive(self) -> None:
        prefix, lock, _ = self.make_archived_mode_prefix()
        errors = checker.bundled_tree_errors(prefix, lock, None)
        self.assertTrue(any("--archive is required" in e for e in errors), errors)

    def test_release_refuses_an_archive_other_than_the_lock(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        other = Path(self.tmp.name) / "other.tar.gz"
        other.write_bytes(archive.read_bytes() + b"\0")
        errors = checker.bundled_tree_errors(prefix, lock, other)
        self.assertTrue(any("not pulp.lock's" in e for e in errors), errors)

    def test_release_refuses_changed_content(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        (prefix / "share/pulp/vellum-sdk/0.2.2/sdk/lib/libvellum.1.dylib").write_bytes(b"DYLIB")
        errors = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertTrue(any("lib/libvellum.1.dylib differs" in e for e in errors), errors)

    def test_release_refuses_a_changed_file_mode(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        (prefix / "share/pulp/vellum-sdk/0.2.2/sdk/bin/vellum-app-host").chmod(0o644)
        errors = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertTrue(any("bin/vellum-app-host has mode 0644, not the archive's 0755" in e
                            for e in errors), errors)

    def test_release_refuses_an_added_file(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        (prefix / "share/pulp/vellum-sdk/0.2.2/sdk/lib/extra.dylib").write_bytes(b"extra")
        errors = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertTrue(any("lib/extra.dylib is not part of" in e for e in errors), errors)

    def test_release_refuses_a_missing_file(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        (prefix / "share/pulp/vellum-sdk/0.2.2/sdk/bin/vellum-app-host").unlink()
        errors = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertTrue(any("bin/vellum-app-host is missing" in e for e in errors), errors)

    def test_release_refuses_a_retargeted_symlink(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        link = prefix / "share/pulp/vellum-sdk/0.2.2/sdk/lib/libvellum.dylib"
        link.unlink()
        os.symlink("cmake", link)
        errors = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertTrue(any("lib/libvellum.dylib links elsewhere" in e for e in errors), errors)

    def test_release_refuses_a_changed_vellum_cli(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        (prefix / "share/pulp/vellum-sdk/0.2.2/vellum_cli.py").write_text("tampered\n",
                                                                       encoding="utf-8")
        errors = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertTrue(any("0.2.2/vellum_cli.py differs" in e for e in errors), errors)

    def test_release_refuses_a_bundle_without_the_vellum_cli(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        (prefix / "share/pulp/vellum-sdk/0.2.2/vellum_cli.py").unlink()
        errors = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertTrue(any("vellum_cli.py is missing" in e for e in errors), errors)

    def test_release_refuses_a_record_that_narrows_the_compared_tree(self) -> None:
        # A record naming "sdk/" must not let a tampered CLI beside sdk/ ship.
        prefix, lock, archive = self.make_archived_mode_prefix()
        base = prefix / "share/pulp/vellum-sdk/0.2.2"
        record_path = base / "pulp-vellum-provenance.json"
        record = json.loads(record_path.read_text(encoding="utf-8"))
        record["bundled"] = "sdk/"
        record_path.write_text(json.dumps(record), encoding="utf-8")
        (base / "vellum_cli.py").write_text("tampered\n", encoding="utf-8")
        errors = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertTrue(any("names the bundled tree 'sdk/'" in e for e in errors), errors)

    def test_release_passes_the_pinned_archive_to_the_gate(self) -> None:
        self.assertIn('check_vellum_sdk_staging.py sdk-staging --lock pulp.lock \\\n'
                      '              --archive "$RUNNER_TEMP/vellum-sdk.tar.gz"', WORKFLOW)

    def test_release_runs_the_gate_with_the_lock(self) -> None:
        self.assertIn("check_vellum_sdk_staging.py sdk-staging --lock pulp.lock", WORKFLOW)

    def test_missing_target_fails(self) -> None:
        prefix = self.make_prefix()
        (prefix / "lib/cmake/Pulp/PulpTargets.cmake").unlink()
        self.assertIn(
            "the installed CMake package has no Pulp::vellum target", checker.check(prefix)
        )

    def test_audio_only_or_commented_target_fails(self) -> None:
        prefix = self.make_prefix()
        targets = prefix / "lib/cmake/Pulp/PulpTargets.cmake"
        for text in (
            "add_library(Pulp::vellum-audio STATIC IMPORTED)\n",
            "# add_library(Pulp::vellum STATIC IMPORTED)\n",
            "# mentions Pulp::vellum only in a comment\n",
        ):
            targets.write_text(text, encoding="utf-8")
            self.assertIn(
                "the installed CMake package has no Pulp::vellum target",
                checker.check(prefix),
                text,
            )


class ReleaseWorkflowWiringTests(unittest.TestCase):
    """Bind the release-cli.yml wiring the checker relies on."""

    def test_empty_bridge_flags_array_is_bash32_safe(self) -> None:
        self.assertIn('${VELLUM_FLAGS[@]+"${VELLUM_FLAGS[@]}"}', WORKFLOW)
        self.assertNotIn('"${VELLUM_FLAGS[@]}"', WORKFLOW.replace(
            '${VELLUM_FLAGS[@]+"${VELLUM_FLAGS[@]}"}', ""))

    def test_digest_is_verified_before_extraction(self) -> None:
        shasum = WORKFLOW.index('shasum -a 256 -c -')
        extract = WORKFLOW.index('tar -xzf "$VELLUM_ARCHIVE"')
        self.assertLess(shasum, extract)
        self.assertLess(WORKFLOW.index("python3 -I tools/deps/pulp_lock.py"), shasum)
        self.assertIn("--proto '=https'", WORKFLOW)
        self.assertIn('rm -rf "$VELLUM_ROOT"', WORKFLOW)

    def test_bridge_flags_and_staged_checks_are_wired(self) -> None:
        for flag in (
            "-DPULP_ENABLE_PULP_VELLUM=ON",
            "-DPULP_ENABLE_PULP_VELLUM_AUDIO=ON",
            "-DPULP_ENABLE_PULP_VELLUM_COMPONENTS=ON",
            '-DCMAKE_PREFIX_PATH=$VELLUM_ROOT/sdk',
        ):
            self.assertIn(flag, WORKFLOW)
        install = WORKFLOW.index("cmake --install build-sdk --prefix sdk-staging")
        bundle = WORKFLOW.index("tools/scripts/bundle_vellum_sdk.py", install)
        check = WORKFLOW.index("tools/scripts/check_vellum_sdk_staging.py sdk-staging", install)
        self.assertLess(install, bundle)
        self.assertLess(bundle, check)

    def test_release_configures_a_consumer_against_only_the_staged_prefix(self) -> None:
        check = WORKFLOW.index("tools/scripts/check_vellum_sdk_staging.py sdk-staging")
        smoke = WORKFLOW.index("vellum-consumer-smoke", check)
        self.assertIn('-DCMAKE_PREFIX_PATH="$PWD/sdk-staging"', WORKFLOW[smoke:smoke + 2500])
        self.assertIn("find_package(Vellum CONFIG REQUIRED PATHS", WORKFLOW[smoke:smoke + 2500])

    def test_matrix_lists_all_bridge_archives_for_darwin_arm64(self) -> None:
        import json

        matrix = json.loads(
            (REPO / "tools/scripts/release_product_matrix.json").read_text(encoding="utf-8")
        )
        self.assertEqual(
            sorted(matrix["platform_library_stems"]["darwin-arm64"]),
            ["pulp-vellum", "pulp-vellum-audio", "pulp-vellum-components", "pulp-vellum-scripted"],
        )

    def test_config_hints_staged_vellum_and_stays_optional(self) -> None:
        text = (REPO / "tools/cmake/PulpConfig.cmake.in").read_text(encoding="utf-8")
        self.assertIn("share/pulp/vellum-sdk/*/sdk", text)
        self.assertRegex(text, r"find_package\(Vellum [^)]*CONFIG QUIET HINTS")
        self.assertNotIn("find_dependency(Vellum", text)


if __name__ == "__main__":
    unittest.main()
