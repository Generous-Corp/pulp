#!/usr/bin/env python3
import hashlib
import json
import os
import re
import subprocess
import tarfile
import tempfile
import unittest
from unittest import mock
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
        # Every Vellum release carries its notice; staging requires it.
        notice = root / "share/pulp/vellum-sdk/0.2.2/sdk/share/doc/Vellum/NOTICE.md"
        notice.parent.mkdir(parents=True)
        notice.write_text("Vellum notice\n", encoding="utf-8")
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

    def test_windows_needs_the_windows_library_name(self) -> None:
        prefix = self.make_prefix()
        for platform in ("windows-x64", "windows-arm64"):
            self.assertIn("lib/pulp-vellum.lib is missing", checker.check(prefix, platform))
        (prefix / "lib/libpulp-vellum.a").rename(prefix / "lib/pulp-vellum.lib")
        for platform in ("windows-x64", "windows-arm64"):
            self.assertEqual(checker.check(prefix, platform), [])
        self.assertIn("lib/libpulp-vellum.a is missing", checker.check(prefix, "linux-x64"))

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
    MANIFEST = "5" * 64

    def make_mode_prefix(self, record: dict | None) -> tuple[Path, Path]:
        prefix = self.make_prefix()
        config = prefix / "lib/cmake/Pulp/PulpConfig.cmake"
        config.write_text('set(PULP_SDK_UI_FROM_VELLUM "ON")\n', encoding="utf-8")
        if record is not None:
            path = prefix / "share/pulp/vellum-sdk/0.2.2/pulp-vellum-provenance.json"
            path.write_text(json.dumps(record), encoding="utf-8")
        lock = Path(self.tmp.name) / "pulp.lock"
        lock.write_text(json.dumps({"schema": "pulp.lock.v2", "vellum": {"tag": "v0.2.2",
            "sdk": {"darwin-arm64": {"digest": self.DIGEST,
                                               "manifest_digest": self.MANIFEST,
                                               "url": "https://example.invalid/v.tar.gz"}}}}),
                        encoding="utf-8")
        return prefix, lock

    def pinned(self, **changes) -> dict:
        record = {"schema": "pulp.vellum-sdk-provenance.v1", "version": "0.2.2",
                  "source": "pinned-release", "tag": "v0.2.2", "archive_sha256": self.DIGEST,
                  "manifest_sha256": self.MANIFEST, "bundled": ".", "verified": True}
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
        # Simulate the CMake install, independent of the test runner's umask.
        for here, _, _ in os.walk(sdk):
            os.chmod(here, 0o755)
        archive = Path(self.tmp.name) / "vellum-sdk.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            tar.add(sdk, arcname="sdk")
            tar.add(cli, arcname="vellum_cli.py")
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        manifest = checker.bundle_vellum_sdk.archive_manifest_digest(archive, digest)
        lock.write_text(json.dumps({"schema": "pulp.lock.v2", "vellum": {"tag": "v0.2.2",
            "sdk": {"darwin-arm64": {"digest": digest,
                                               "manifest_digest": manifest,
                                               "url": "https://example.invalid/v.tar.gz"}}}}),
                        encoding="utf-8")
        record = self.pinned(archive_sha256=digest, manifest_sha256=manifest)
        (prefix / "share/pulp/vellum-sdk/0.2.2/pulp-vellum-provenance.json").write_text(
            json.dumps(record), encoding="utf-8")
        return prefix, lock, archive

    def test_release_accepts_a_bundle_identical_to_the_pinned_archive(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        self.assertEqual(checker.provenance_errors(prefix, lock), [])
        self.assertEqual(checker.bundled_tree_errors(prefix, lock, archive), [])

    def test_release_refuses_a_record_checked_against_another_manifest(self) -> None:
        errors = self.gate(*self.make_mode_prefix(self.pinned(manifest_sha256="0" * 64)))
        self.assertTrue(any("not pulp.lock's vellum.sdk_manifest_digest" in e for e in errors), errors)

    def test_release_refuses_a_lock_whose_manifest_anchor_is_not_its_archives(self) -> None:
        # A lock edited to match a forged manifest: the archive itself says otherwise.
        prefix, lock, archive = self.make_archived_mode_prefix()
        data = json.loads(lock.read_text(encoding="utf-8"))
        data["vellum"]["sdk"]["darwin-arm64"]["manifest_digest"] = "0" * 64
        lock.write_text(json.dumps(data), encoding="utf-8")
        errors = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertTrue(any("is not the staging manifest of its pinned v0.2.2 archive" in e
                            for e in errors), errors)

    def test_release_refuses_a_symlinked_record(self) -> None:
        # A record that points outside the SDK: the SDK would ship only the link.
        prefix, lock, archive = self.make_archived_mode_prefix()
        record = prefix / "share/pulp/vellum-sdk/0.2.2/pulp-vellum-provenance.json"
        outside = Path(self.tmp.name) / "outside-record.json"
        outside.write_bytes(record.read_bytes())
        record.unlink()
        os.symlink(outside, record)
        errors = checker.provenance_errors(prefix, lock)
        self.assertTrue(any("is a symlink" in e for e in errors), errors)
        tree = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertTrue(any("pulp-vellum-provenance.json" in e for e in tree), tree)

    def test_install_provenance_reads_the_staging_manifest_once(self) -> None:
        # Hashing one read and checking the copy against another would let the
        # record name a manifest other than the one that verified the files.
        text = (Path(__file__).resolve().parents[2] / "integrations/pulp-vellum/cmake/"
                "PulpVellumSdkProvenance.cmake").read_text(encoding="utf-8")
        reads = re.findall(r'file\((\w+)\s+"\$\{_manifest\}"', text)
        self.assertEqual(reads, ["READ"], reads)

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

    def test_release_passes_the_pinned_archive_and_the_built_mode_to_the_gate(self) -> None:
        self.assertIn('check_vellum_sdk_staging.py sdk-staging --lock pulp.lock \\\n'
                      '              --platform "$MATRIX_PLATFORM" \\\n'
                      '              --expect-ui-from-vellum "$UI_FROM_VELLUM" \\\n'
                      '              --archive "$RUNNER_TEMP/vellum-sdk.tar.gz"', WORKFLOW)
        self.assertIn("s/^PULP_UI_FROM_VELLUM_IN_TREE:BOOL=//p' build-sdk/CMakeCache.txt", WORKFLOW)

    # The release build states its UI mode; the artifact must record the same.
    def run_gate(self, prefix: Path, lock: Path | None, *extra: str) -> tuple[int, str]:
        args = [sys.executable, str(Path(checker.__file__)), str(prefix)]
        if lock is not None:
            args += ["--lock", str(lock)]
        args += list(extra)
        done = subprocess.run(
            args,
            capture_output=True, text=True, encoding="utf-8", check=False)
        return done.returncode, done.stdout + done.stderr

    def test_the_gate_requires_the_built_mode(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        code, out = self.run_gate(prefix, lock, "--archive", str(archive))
        self.assertEqual(code, 1, out)
        self.assertIn("--expect-ui-from-vellum is required", out)
        code, out = self.run_gate(prefix, lock, "--archive", str(archive),
                                  "--expect-ui-from-vellum", "ON")
        self.assertEqual(code, 0, out)  # control: the same SDK passes once the mode is given

    def test_missing_or_unrecognised_mode_metadata_fails_closed(self) -> None:
        cases = {
            "no PulpConfig": None,
            "no mode line": "# nothing here\n",
            "unrecognised value": 'set(PULP_SDK_UI_FROM_VELLUM "MAYBE")\n',
            "two mode lines": 'set(PULP_SDK_UI_FROM_VELLUM "OFF")\nset(PULP_SDK_UI_FROM_VELLUM "ON")\n',
        }
        for name, text in cases.items():
            for expected in ("ON", "OFF"):
                with self.subTest(name, expected=expected):
                    self.tearDown(); self.setUp()
                    prefix, lock, archive = self.make_archived_mode_prefix()
                    config = prefix / "lib/cmake/Pulp/PulpConfig.cmake"
                    if text is None:
                        config.unlink()
                    else:
                        config.write_text(text, encoding="utf-8")
                    code, out = self.run_gate(prefix, lock, "--archive", str(archive),
                                              "--expect-ui-from-vellum", expected)
                    self.assertEqual(code, 1, out)
                    self.assertIn("PulpConfig.cmake", out)

    def test_a_mode_other_than_the_build_configured_fails(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        code, out = self.run_gate(prefix, lock, "--archive", str(archive),
                                  "--expect-ui-from-vellum", "OFF")
        self.assertEqual(code, 1, out)
        self.assertIn("but the release build configured OFF", out)
        # And a standard SDK cannot pass as one built in the Vellum mode.
        (prefix / "lib/cmake/Pulp/PulpConfig.cmake").write_text(
            'set(PULP_SDK_UI_FROM_VELLUM "OFF")\n', encoding="utf-8")
        code, out = self.run_gate(prefix, lock, "--expect-ui-from-vellum", "ON")
        self.assertEqual(code, 1, out)
        self.assertIn("but the release build configured ON", out)

    def test_mode_only_checks_standard_sdk_record(self) -> None:
        prefix = self.make_prefix()
        config = prefix / "lib/cmake/Pulp/PulpConfig.cmake"
        config.write_text('set(PULP_SDK_UI_FROM_VELLUM "OFF")\n', encoding="utf-8")
        code, out = self.run_gate(prefix, None, "--mode-only",
                                  "--expect-ui-from-vellum", "OFF")
        self.assertEqual(code, 0, out)
        config.write_text('set(PULP_SDK_UI_FROM_VELLUM "ON")\n', encoding="utf-8")
        code, out = self.run_gate(prefix, None, "--mode-only",
                                  "--expect-ui-from-vellum", "OFF")
        self.assertEqual(code, 1, out)

    def test_a_standard_sdk_built_standard_passes_without_vellum_checks(self) -> None:
        prefix = self.make_prefix()
        (prefix / "lib/cmake/Pulp/PulpConfig.cmake").write_text(
            'set(PULP_SDK_UI_FROM_VELLUM "OFF")\n', encoding="utf-8")
        lock = Path(self.tmp.name) / "pulp.lock"
        lock.write_text(json.dumps({"schema": "pulp.lock.v2", "vellum": {"tag": "v0.2.2",
            "sdk": {"darwin-arm64": {"digest": self.DIGEST}}}}),
                        encoding="utf-8")
        code, out = self.run_gate(prefix, lock, "--expect-ui-from-vellum", "OFF")
        self.assertEqual(code, 0, out)
        code, out = self.run_gate(prefix, lock, "--expect-ui-from-vellum", "perhaps")
        self.assertEqual(code, 1, out)
        self.assertIn("is not a CMake boolean", out)

    # The gate does not evaluate CMake: any other assignment of the mode fails.
    def test_an_assignment_after_the_recorded_mode_fails(self) -> None:
        overrides = {
            "unquoted": 'set(PULP_SDK_UI_FROM_VELLUM ON)',
            "lower-case command": 'SET(PULP_SDK_UI_FROM_VELLUM "ON")',
            "cache": 'set(PULP_SDK_UI_FROM_VELLUM ON CACHE BOOL "" FORCE)',
            "same line as a condition": 'if(TRUE) set(PULP_SDK_UI_FROM_VELLUM ON) endif()',
            "split over lines": 'set(\n  PULP_SDK_UI_FROM_VELLUM ON)',
            "unset": 'unset(PULP_SDK_UI_FROM_VELLUM)',
            "option": 'option(PULP_SDK_UI_FROM_VELLUM "" ON)',
        }
        for name, line in overrides.items():
            with self.subTest(name):
                self.tearDown(); self.setUp()
                prefix, lock, archive = self.make_archived_mode_prefix()
                (prefix / "lib/cmake/Pulp/PulpConfig.cmake").write_text(
                    f'set(PULP_SDK_UI_FROM_VELLUM "OFF")\n{line}\n', encoding="utf-8")
                code, out = self.run_gate(prefix, lock, "--archive", str(archive),
                                          "--expect-ui-from-vellum", "OFF")
                self.assertEqual(code, 1, out)
                self.assertIn("PULP_SDK_UI_FROM_VELLUM", out)

    def test_an_assignment_in_another_installed_cmake_file_fails(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        (prefix / "lib/cmake/Pulp/PulpConfig.cmake").write_text(
            'set(PULP_SDK_UI_FROM_VELLUM "OFF")\n', encoding="utf-8")
        (prefix / "lib/cmake/Pulp/PulpExtra.cmake").write_text(
            "set(PULP_SDK_UI_FROM_VELLUM ON)\n", encoding="utf-8")
        code, out = self.run_gate(prefix, lock, "--expect-ui-from-vellum", "OFF")
        self.assertEqual(code, 1, out)
        self.assertIn("lib/cmake/Pulp/PulpExtra.cmake:1 assigns the UI mode", out)

    def test_the_real_config_and_installed_helpers_read_cleanly(self) -> None:
        # Control for the two tests above: the shipped template and the
        # installed CMake that reads the mode are not mistaken for assignments.
        prefix = self.make_prefix()
        cmake_dir = prefix / "lib/cmake/Pulp"
        template = (REPO / "tools/cmake/PulpConfig.cmake.in").read_text(encoding="utf-8")
        for mode in ("ON", "OFF"):
            with self.subTest(mode):
                (cmake_dir / "PulpConfig.cmake").write_text(
                    template.replace("@PULP_SDK_UI_FROM_VELLUM@", mode), encoding="utf-8")
                for helper in ("tools/cmake/PulpUtils.cmake",
                               "integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake",
                               "integrations/pulp-vellum/cmake/PulpVellumUiCompat.cmake",
                               "integrations/pulp-vellum/cmake/PulpVellumUiInTree.cmake"):
                    source = REPO / helper
                    (cmake_dir / source.name).write_text(
                        source.read_text(encoding="utf-8"), encoding="utf-8")
                self.assertEqual(checker.recorded_ui_mode(prefix), (mode == "ON", None))

    # The archive is read once; what is hashed is what is extracted.
    def test_an_archive_swapped_after_its_check_is_not_what_gets_compared(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        tampered_src = Path(self.tmp.name) / "tampered"
        (tampered_src / "sdk").mkdir(parents=True)
        (tampered_src / "sdk/evil").write_text("evil\n", encoding="utf-8")
        tampered = Path(self.tmp.name) / "tampered.tar.gz"
        with tarfile.open(tampered, "w:gz") as tar:
            tar.add(tampered_src / "sdk", arcname="sdk")
        real_extract = checker.bundle_vellum_sdk._safe_extract

        def swap_then_extract(source: Path, destination: Path) -> None:
            os.replace(tampered, archive)  # the path changes between hash and extract
            real_extract(source, destination)

        with mock.patch.object(checker.bundle_vellum_sdk, "_safe_extract", swap_then_extract):
            errors = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertEqual(errors, [])
        self.assertFalse(tampered.exists())  # control: the swap happened

    # Real directories down to the one pinned version, and nothing beside it.
    def test_a_symlinked_version_directory_is_refused(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        base = prefix / "share/pulp/vellum-sdk"
        os.rename(base / "0.2.2", base / "real")
        os.symlink("real", base / "0.2.2")
        errors = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertTrue(any("share/pulp/vellum-sdk/0.2.2 is a symlink" in e for e in errors), errors)

    def test_a_symlinked_parent_directory_is_refused(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        os.rename(prefix / "share/pulp", prefix / "share/elsewhere")
        os.symlink("elsewhere", prefix / "share/pulp")
        errors = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertTrue(any("share/pulp is a symlink" in e for e in errors), errors)

    def test_an_extra_version_beside_the_pin_is_refused(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        (prefix / "share/pulp/vellum-sdk/0.2.1/sdk").mkdir(parents=True)
        errors = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertTrue(any("share/pulp/vellum-sdk/0.2.1 is not pulp.lock's" in e
                            for e in errors), errors)

    # Directories are part of the comparison.
    def make_archive_with_empty_dir(self) -> tuple[Path, Path, Path]:
        prefix, lock, archive = self.make_archived_mode_prefix()
        base = prefix / "share/pulp/vellum-sdk/0.2.2"
        (base / "sdk/share/empty").mkdir(parents=True)
        os.chmod(base / "sdk/share/empty", 0o755)
        os.chmod(base / "sdk/share", 0o755)
        with tarfile.open(archive, "w:gz") as tar:
            tar.add(base / "sdk", arcname="sdk")
            tar.add(base / "vellum_cli.py", arcname="vellum_cli.py")
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        manifest = checker.bundle_vellum_sdk.archive_manifest_digest(archive, digest)
        lock.write_text(json.dumps({"schema": "pulp.lock.v2", "vellum": {"tag": "v0.2.2",
            "sdk": {"darwin-arm64": {"digest": digest,
                                               "manifest_digest": manifest}}}}),
                        encoding="utf-8")
        record_path = base / "pulp-vellum-provenance.json"
        record_path.write_text(json.dumps(self.pinned(archive_sha256=digest, manifest_sha256=manifest)),
                               encoding="utf-8")
        self.assertEqual(checker.bundled_tree_errors(prefix, lock, archive), [])  # control
        return prefix, lock, archive

    def test_a_missing_empty_directory_is_refused(self) -> None:
        prefix, lock, archive = self.make_archive_with_empty_dir()
        (prefix / "share/pulp/vellum-sdk/0.2.2/sdk/share/empty").rmdir()
        errors = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertTrue(any("sdk/share/empty is missing" in e for e in errors), errors)

    def test_an_added_empty_directory_is_refused(self) -> None:
        prefix, lock, archive = self.make_archive_with_empty_dir()
        (prefix / "share/pulp/vellum-sdk/0.2.2/sdk/share/extra").mkdir()
        errors = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertTrue(any("sdk/share/extra is not part of" in e for e in errors), errors)

    @unittest.skipUnless(os.name == "posix", "Unix directory modes")
    def test_private_verification_uses_install_directory_modes(self) -> None:
        prefix, lock, archive = self.make_archived_mode_prefix()
        root = prefix / "share/pulp/vellum-sdk/0.2.2"
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        installed = checker.bundle_vellum_sdk.installed_tree_error
        original = os.umask(0o077)
        try:
            self.assertIsNone(installed(root, archive, digest))
            self.assertEqual(checker.bundled_tree_errors(prefix, lock, archive), [])
            (root / "sdk/bin").chmod(0o700)
            self.assertIn("sdk/bin differs", installed(root, archive, digest) or "")
            errors = checker.bundled_tree_errors(prefix, lock, archive)
            self.assertTrue(any("sdk/bin has mode 0700" in e for e in errors), errors)
            self.assertEqual((root / "sdk/bin").stat().st_mode & 0o777, 0o700)
        finally:
            after = os.umask(original)
        self.assertEqual(after, 0o077)

    def test_a_changed_directory_mode_is_refused(self) -> None:
        prefix, lock, archive = self.make_archive_with_empty_dir()
        os.chmod(prefix / "share/pulp/vellum-sdk/0.2.2/sdk/share/empty", 0o700)
        errors = checker.bundled_tree_errors(prefix, lock, archive)
        self.assertTrue(any("sdk/share/empty has mode 0700, not the archive's 0755" in e
                            for e in errors), errors)

    def test_an_unreadable_directory_fails_instead_of_reading_as_empty(self) -> None:
        if os.geteuid() == 0:
            self.skipTest("root reads any directory")
        prefix, lock, archive = self.make_archive_with_empty_dir()
        locked = prefix / "share/pulp/vellum-sdk/0.2.2/sdk/lib"
        os.chmod(locked, 0)
        try:
            errors = checker.bundled_tree_errors(prefix, lock, archive)
        finally:
            os.chmod(locked, 0o755)
        self.assertTrue(any("cannot be read completely" in e for e in errors), errors)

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
        verifier = WORKFLOW.index("tools/scripts/bundle_vellum_sdk.py")
        self.assertLess(shasum, verifier)
        self.assertLess(WORKFLOW.index("python3 -I tools/deps/pulp_lock.py"), shasum)
        self.assertIn("--proto '=https'", WORKFLOW)
        # Only the pre-cutover recipe extracts the archive (its bridge
        # prefix), and only after the digest check above. The Vellum-mode
        # recipe keeps the archive solely as the staging verifier's reference.
        extract = WORKFLOW.index('tar -xzf "$VELLUM_ARCHIVE"')
        self.assertLess(shasum, extract)
        self.assertEqual(WORKFLOW.count('tar -xzf "$VELLUM_ARCHIVE"'), 1)
        pre_branch = WORKFLOW.rindex('[ "$SOURCE_PRE_CUTOVER" -eq 1 ]; then', 0, extract)
        self.assertGreater(pre_branch, shasum)

    def test_bridge_flags_and_staged_checks_are_wired(self) -> None:
        for flag in (
            "-DPULP_ENABLE_PULP_VELLUM=ON",
            "-DPULP_ENABLE_PULP_VELLUM_AUDIO=ON",
            "-DPULP_ENABLE_PULP_VELLUM_COMPONENTS=ON",
            "-DPULP_UI_FROM_VELLUM_IN_TREE=ON",
        ):
            self.assertIn(flag, WORKFLOW)
        install = WORKFLOW.index("cmake --install build-sdk --prefix sdk-staging")
        bundle = WORKFLOW.index("tools/scripts/bundle_vellum_sdk.py", install)
        check = WORKFLOW.index("tools/scripts/check_vellum_sdk_staging.py sdk-staging", install)
        self.assertLess(install, bundle)
        self.assertLess(bundle, WORKFLOW.index("--archive", bundle))

    def test_release_rejects_dangling_forbidden_archives(self) -> None:
        gate = WORKFLOW[WORKFLOW.index("SDK_UI_FROM_VELLUM"):WORKFLOW.index("python3 - <<'PY'", WORKFLOW.index("SDK_UI_FROM_VELLUM"))]
        self.assertIn("[ -L sdk-staging/lib/libpulp-view.a ]", gate)
        self.assertIn("[ -L sdk-staging/lib/libpulp-view-core.a ]", gate)

    def test_release_forbidden_archive_check_catches_dangling_links(self) -> None:
        gate = WORKFLOW[WORKFLOW.index("if [ \"$SDK_UI_FROM_VELLUM\" = \"ON\" ]"):WORKFLOW.index("fi", WORKFLOW.index("if [ \"$SDK_UI_FROM_VELLUM\" = \"ON\" ]"))]
        self.assertIn("[ -L sdk-staging/lib/libpulp-view.a ]", gate)

    def test_release_resolves_the_pinned_vellum_rather_than_a_prefix_path(self) -> None:
        # In the Vellum UI mode `cmake --install` stages the Vellum the
        # configure resolved. Only a copy the resolver staged with
        # bundle_vellum_sdk.py is recorded as the verified pinned release; a
        # CMAKE_PREFIX_PATH at the raw extracted archive is recorded as local,
        # and bundle_vellum_sdk.py then refuses the SDK.
        # Only the pre-cutover recipe (no Vellum UI mode) passes the extracted
        # archive as a prefix; the Vellum-mode branch never does.
        vellum_mode = WORKFLOW.index(
            'elif [[ "${{ matrix.platform }}" == darwin-* ]] && [ "$PULP_RELEASE_UI_FROM_VELLUM" = ON ]; then')
        configure_at = WORKFLOW.index("cmake -S . -B build-sdk", vellum_mode)
        self.assertNotIn("-DCMAKE_PREFIX_PATH=$VELLUM_ROOT", WORKFLOW[vellum_mode:configure_at])
        self.assertEqual(WORKFLOW.count("-DCMAKE_PREFIX_PATH=$VELLUM_ROOT"), 1)
        self.assertLess(WORKFLOW.index("-DCMAKE_PREFIX_PATH=$VELLUM_ROOT"), vellum_mode)
        flags = WORKFLOW.index("VELLUM_FLAGS=(\n", vellum_mode)
        configure = WORKFLOW.index("cmake -S . -B build-sdk", flags)
        for line in (
            "export PULP_VELLUM=pinned",
            'export PULP_VELLUM_SDK_ROOT="$RUNNER_TEMP/pulp-vellum-root"',
            'export PULP_VELLUM_SDK_CACHE="$RUNNER_TEMP/pulp-vellum-cache"',
        ):
            at = WORKFLOW.index(line)
            self.assertLess(at, configure, line)

    def test_release_configures_a_consumer_against_only_the_staged_prefix(self) -> None:
        check = WORKFLOW.index("tools/scripts/check_vellum_sdk_staging.py sdk-staging")
        smoke = WORKFLOW.index("vellum-consumer-smoke", check)
        self.assertIn('-DCMAKE_PREFIX_PATH="$PWD/sdk-staging"', WORKFLOW[smoke:smoke + 2500])
        self.assertIn("find_package(Vellum CONFIG REQUIRED PATHS", WORKFLOW[smoke:smoke + 2500])

    def test_release_consumer_targets_the_architecture_of_its_sdk(self) -> None:
        # Both macOS SDKs are built on Apple Silicon. Run the consumer check in
        # bash with a stand-in cmake and read the architecture it was given.
        start = WORKFLOW.index('            VELLUM_SMOKE="$RUNNER_TEMP/vellum-consumer-smoke"')
        end = WORKFLOW.index("\n          fi\n", WORKFLOW.index('cmake -S "$VELLUM_SMOKE"', start))
        script = "\n".join(line[10:] for line in WORKFLOW[start:end].splitlines())
        for platform, arch in (("darwin-arm64", "arm64"), ("darwin-x64", "x86_64")):
            with self.subTest(platform=platform), tempfile.TemporaryDirectory() as tmp:
                result = subprocess.run(
                    ["bash", "-euo", "pipefail", "-c", 'cmake() { printf "%s\\n" "$@"; }\n' + script],
                    env={"PATH": os.environ["PATH"], "RUNNER_TEMP": tmp, "MATRIX_PLATFORM": platform},
                    cwd=tmp, capture_output=True, encoding="utf-8")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(f"-DCMAKE_OSX_ARCHITECTURES={arch}", result.stdout.splitlines())

    def test_mac_recipe_never_takes_linux_or_an_old_intel_source(self) -> None:
        # Each macOS condition is run in bash for every platform and source age.
        import itertools

        start = WORKFLOW.index("          VELLUM_FLAGS=(-DPULP_UI_FROM_VELLUM_IN_TREE=OFF)")
        fetch = re.search(r"          if (.+?); then\n", WORKFLOW[start:], re.S)
        bundle = re.search(r"          elif (\{ \[ \"\$MATRIX_PLATFORM\" = \"darwin-arm64\".+?); then\n", WORKFLOW, re.S)
        for condition in (fetch, bundle):
            self.assertIsNotNone(condition)
            for platform, mode, old in itertools.product(
                    ("darwin-arm64", "darwin-x64", "linux-x64"), ("ON", "OFF"), ("0", "1")):
                script = condition.group(1).replace("${{ matrix.platform }}", platform)
                took = subprocess.run(
                    ["bash", "-c", f"if {script}; then exit 0; else exit 9; fi"],
                    env={"MATRIX_PLATFORM": platform, "PULP_RELEASE_UI_FROM_VELLUM": mode,
                         "SOURCE_PRE_CUTOVER": old, "PULP_RELEASE_SOURCE_PRE_CUTOVER": old},
                    capture_output=True, encoding="utf-8")
                self.assertIn(took.returncode, (0, 9), took.stderr)
                expected = (platform.startswith("darwin-") and mode == "ON") or (
                    platform == "darwin-arm64" and old == "1")
                with self.subTest(platform=platform, mode=mode, old=old):
                    self.assertEqual(took.returncode == 0, expected)

    def test_matrix_lists_all_bridge_archives_for_both_macos_architectures(self) -> None:
        import json

        matrix = json.loads(
            (REPO / "tools/scripts/release_product_matrix.json").read_text(encoding="utf-8")
        )
        expected = ["pulp-vellum", "pulp-vellum-audio", "pulp-vellum-components", "pulp-vellum-scripted"]
        self.assertEqual(sorted(matrix["platform_library_stems"]["darwin-arm64"]), expected)
        self.assertEqual(sorted(matrix["platform_library_stems"]["darwin-x64"]), expected)

    def test_config_hints_staged_vellum_and_stays_optional(self) -> None:
        text = (REPO / "tools/cmake/PulpConfig.cmake.in").read_text(encoding="utf-8")
        self.assertIn("share/pulp/vellum-sdk/*/sdk", text)
        self.assertRegex(text, r"find_package\(Vellum [^)]*CONFIG QUIET HINTS")
        self.assertNotIn("find_dependency(Vellum", text)


if __name__ == "__main__":
    unittest.main()
