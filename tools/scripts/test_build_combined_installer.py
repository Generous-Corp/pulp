#!/usr/bin/env python3
"""Contract tests for the combined macOS installer component graph."""

from __future__ import annotations

import os
import concurrent.futures
import hashlib
import json
from pathlib import Path
import plistlib
import re
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest
from unittest import mock

import combined_installer_payload as payload
from bundle_vellum_sdk import MANIFEST_NAME, manifest_bytes, staged_sdk_root


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/scripts/build_combined_installer.sh"
DECLARED_SCRIPT_INPUTS = ("tools/deps/pulp_lock.py", "tools/deps/vellum_release.py")


class BundleManifestTest(unittest.TestCase):
    @unittest.skipUnless(sys.platform == "darwin", "requires macOS package tools")
    def test_productbuild_references_with_spaces(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            name = "Forge Modular.au.pkg"
            receipt = "com.example.forge.fixture"
            bundle = "Fixture.app"
            executable = root / "payload" / "Applications" / bundle / "Contents" / "MacOS" / "Fixture"
            executable.parent.mkdir(parents=True)
            executable.write_bytes(b"fixture")
            distribution = root / "distribution.xml"
            distribution.write_text(
                '<installer-gui-script minSpecVersion="2"><title>Fixture</title>'
                '<choices-outline><line choice="app"/></choices-outline>'
                f'<choice id="app"><pkg-ref id="{receipt}"/></choice>'
                f'<pkg-ref id="{receipt}" version="1">{name}</pkg-ref>'
                '</installer-gui-script>', encoding="utf-8")
            archive = root / "product.pkg"
            expanded = root / "expanded"
            for argv in (
                ("pkgbuild", "--root", root / "payload", "--identifier", receipt,
                 "--version", "1", "--install-location", "/", root / name),
                ("productbuild", "--distribution", distribution, "--package-path", root, archive),
                ("pkgutil", "--expand-full", archive, expanded),
            ):
                subprocess.run(argv, check=True, capture_output=True, encoding="utf-8")
            args = (expanded, name, receipt, "app", "/Applications", bundle, "Fixture")
            payload.verify_component(*args)
            snapshot = root / "snapshot.json"
            sidecar = root / "sidecar.json"
            payload.freeze_components(snapshot, sidecar, [name, receipt, "app", str(root / "payload")], [], "1")
            payload.verify_snapshot(expanded, snapshot, sidecar)
            xml = expanded / "Distribution"
            xml.write_text(xml.read_text(encoding="utf-8").replace("</installer-gui-script>",
                f'<pkg-ref id="{receipt}">#other.pkg</pkg-ref></installer-gui-script>'),
                encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "choice/reference mismatch"):
                payload.verify_component(*args)

    def test_manifest_prunes_filtered_trees_and_aborts_on_enumeration_or_read_errors(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "root"
            (root / "CVS").mkdir(parents=True)
            (root / "CVS/private").write_bytes(b"excluded")
            (root / "readable").write_bytes(b"ok")
            output = Path(directory) / "manifest"
            for operation in ("os.scandir", "file_digest"):
                with self.subTest(operation=operation), \
                     mock.patch("combined_installer_payload." + operation,
                                side_effect=OSError("injected manifest failure")), \
                     mock.patch.object(sys, "argv", ["payload", "write-manifest",
                                                    str(output), str(root)]):
                    self.assertEqual(payload.main(), 2)
                    self.assertFalse(output.exists())
            payload.write_signed_payload_manifest(output, [root], ["^CVS$"])
            self.assertEqual(list(json.loads(output.read_text(encoding="utf-8"))["payload"]), ["readable"])

    def test_install_collisions_include_directories_modes_and_unicode_in_both_orders(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            a, b = (Path(directory) / key for key in ("one", "two"))
            (a / "Library").mkdir(parents=True)
            (b / "Library").mkdir(parents=True)
            self.assertEqual(payload.signed_payload_manifest([a, b], []), {})
            (a / "Library" / "Éditor").write_bytes(b"file")
            empty = b / "Library" / "e\u0301ditor"
            empty.mkdir()
            for add_child in (False, True):
                if add_child:
                    (empty / "Contents").mkdir()
                for roots in ([a, b], [b, a]):
                    with self.assertRaisesRegex(ValueError, "overlap"):
                        payload.signed_payload_manifest(roots, [])
            empty.rename(empty.with_name("Other"))
            empty.write_bytes(b"file")
            with self.assertRaisesRegex(ValueError, "overlap"):
                payload.signed_payload_manifest([a, b], [])

    def test_sparse_map_cannot_hide_a_conflicting_parent_in_either_order(self) -> None:
        for kind in ("file", "link"):
            parent = {"Library": [kind, 0o755, "value"]}
            for child in ({"library/Audio": ["directory", 0o755]},
                          {"Library/Audio/Plug-Ins": ["file", 0o644, "digest"]}):
                for inputs in ([parent, child], [child, parent]):
                    with self.assertRaisesRegex(ValueError, "overlap"):
                        payload.public_payload(inputs)

    def test_provider_discovery_refuses_linked_roots_and_ancestors_without_traversal(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            parent = Path(directory)
            other = parent / "outside"
            app = other / "Player.app"
            provider = app / "Contents" / "Frameworks" / payload.VELLUM_PROVIDER
            provider.parent.mkdir(parents=True)
            provider.write_bytes(b"unknown")
            root = parent / "private"
            root.mkdir()
            (root / "Player.app").symlink_to(app)
            (root / "linked").symlink_to(other)
            (root / "Internal.app").mkdir()
            (root / "Internal.app" / "Contents").symlink_to("../Inner")
            (root / "Inner").mkdir()
            (root / "InternalAlias.app").symlink_to("Internal.app")
            for scan in (root, root / "Player.app", root / "linked" / "Player.app",
                         root / "Internal.app"):
                with self.subTest(scan=scan), mock.patch.object(payload, "file_digest") as read:
                    with self.assertRaises(ValueError):
                        payload.verify_vellum_providers(Path("lock"), "arm64", [scan])
                    read.assert_not_called()
            for bad in ("Player.app", "linked", "Internal.app/Contents"):
                (root / bad).unlink()
            with self.assertRaisesRegex(ValueError, "linked provider ancestor"):
                payload.verify_vellum_providers(Path("lock"), "arm64", [root])
            (root / "InternalAlias.app").unlink()
            # An alias beneath a nested framework is supported if both its
            # target and every intermediate link stay within that framework.
            framework = root / "Private.framework"
            (framework / "Versions/A/Resources").mkdir(parents=True)
            (framework / "Versions/Current").symlink_to("A")
            (framework / "Resources").symlink_to("Versions/Current/Resources")
            payload.verify_vellum_providers(Path("lock"), "arm64", [root])
            (framework / "Versions/Current").unlink()
            (framework / "Versions/Current").symlink_to(other)
            with self.assertRaisesRegex(ValueError, "leaves private staging"):
                payload.verify_vellum_providers(Path("lock"), "arm64", [root])

    def test_publication_detects_aliases_and_allows_new_parent(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "actual").mkdir()
            (root / "linked").symlink_to(root / "actual")
            pkg = root / "actual/Product.pkg"
            alias = root / "alias"
            alias.symlink_to(pkg)
            for manifest in (alias, root / "actual", root / "linked/Product.pkg",
                             pkg / "receipt.json", root / "actual/product.pkg"):
                with self.subTest(path=manifest), self.assertRaises(ValueError):
                    payload.validate_outputs([pkg, manifest])
            pkg.write_bytes(b"existing")
            os.link(pkg, root / "hard")
            with self.assertRaisesRegex(ValueError, "alias"):
                payload.validate_outputs([pkg, root / "hard"])
            (root / "hard").unlink()
            fresh = root / "not-created/qa/receipt.json"
            self.assertFalse(fresh.parent.exists())
            (root / "a").write_bytes(b"new")
            (root / "b").write_bytes(b"receipt")
            payload.publish_outputs([(root / "a", pkg), (root / "b", fresh)])
            self.assertEqual(pkg.read_bytes(), b"new")
            self.assertEqual(fresh.read_bytes(), b"receipt")

    def test_publication_rolls_back_second_move_and_interrupt_before_and_after(self) -> None:
        import signal

        for prior in (False, True):
            for fault in ("rename", "interrupt"):
                with self.subTest(prior=prior, fault=fault), tempfile.TemporaryDirectory() as directory:
                    root = Path(directory)
                    pairs = [(root / "new.pkg", root / "old.pkg"),
                             (root / "new.json", root / "old.json")]
                    for source, target in pairs:
                        source.write_bytes(b"new")
                        if prior:
                            target.write_bytes(b"old")
                    original = os.replace

                    def fail_second(source, target):
                        if target == pairs[1][1] and source.name == "new":
                            if fault == "rename":
                                raise OSError("rename failed")
                            original(source, target)
                            os.kill(os.getpid(), signal.SIGTERM)
                        else:
                            original(source, target)

                    with mock.patch.object(os, "replace", fail_second), self.assertRaises(OSError):
                        payload.publish_outputs(pairs)
                    for _, target in pairs:
                        if prior:
                            self.assertEqual(target.read_bytes(), b"old")
                        else:
                            self.assertFalse(target.exists())
                    self.assertFalse(list(root.glob(".pulp-publish-*")))

    def test_read_and_enumeration_errors_never_emit_a_digest(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            bundle = Path(directory)
            (bundle / "sidecar").write_bytes(b"signed resource")
            for operation in ("file_digest", "os.scandir"):
                with self.subTest(operation=operation):
                    with mock.patch.object(sys, "argv", ["payload", "digest", str(bundle)]), \
                         mock.patch("combined_installer_payload." + operation,
                                    side_effect=OSError("injected sidecar failure")), \
                         mock.patch("sys.stdout") as output:
                        self.assertEqual(payload.main(), 2)
                        output.write.assert_not_called()

    def test_literal_newline_file_contributes_its_bytes(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            bundle = Path(directory)
            resource = bundle / "line\nbreak"
            resource.write_bytes(b"original")
            before = payload.bundle_digest(bundle, [])
            resource.write_bytes(b"changed")
            self.assertNotEqual(before, payload.bundle_digest(bundle, []))

    def test_signed_payload_manifest_matches_consumer_identity_shape(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "root"
            app = root / "Applications" / "Foo.app" / "Contents"
            app.mkdir(parents=True)
            (app / "Info.plist").write_bytes(b"signed plist")
            (root / "Library").mkdir()
            (root / "Library" / "Current").symlink_to("../Applications/Foo.app")
            output = Path(directory) / "signed-payload.json"
            payload.write_signed_payload_manifest(output, [root], [])
            document = json.loads(output.read_text(encoding="utf-8"))
            self.assertEqual(document["schema"], payload.SIGNED_PAYLOAD_MANIFEST_SCHEMA)
            self.assertEqual(document["payload"]["Applications/Foo.app/Contents/Info.plist"],
                             ["file", hashlib.sha256(b"signed plist").hexdigest()])
            self.assertEqual(document["payload"]["Library/Current"],
                             ["link", "../Applications/Foo.app"])

    def test_signed_payload_manifest_rejects_overlapping_roots(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            first = Path(directory) / "first"
            second = Path(directory) / "second"
            (first / "Applications").mkdir(parents=True)
            (second / "Applications").mkdir(parents=True)
            (first / "Applications" / "Foo").write_bytes(b"one")
            (second / "Applications" / "Foo").write_bytes(b"two")
            with self.assertRaisesRegex(ValueError, "overlap"):
                payload.signed_payload_manifest([first, second], [])

    def test_vellum_provider_in_content_bundle_uses_containing_bundle(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "content"
            provider = (root / "Foo.component" / "Contents" / "Frameworks"
                        / "libvellum-gpu.dylib")
            provider.parent.mkdir(parents=True)
            provider.write_bytes(b"provider")
            digest = hashlib.sha256(b"provider").hexdigest()
            with mock.patch.object(payload, "pinned_vellum_provider_digest", return_value=digest):
                payload.verify_vellum_providers(Path("pulp.lock"), "arm64", [root])

    def test_vellum_provider_outside_a_bundle_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "content"
            provider = root / "Contents" / "Frameworks" / "libvellum-gpu.dylib"
            provider.parent.mkdir(parents=True)
            provider.write_bytes(b"provider")
            digest = hashlib.sha256(b"provider").hexdigest()
            with mock.patch.object(payload, "pinned_vellum_provider_digest", return_value=digest), \
                 self.assertRaisesRegex(ValueError, "unexpected Vellum UI provider path"):
                payload.verify_vellum_providers(Path("pulp.lock"), "arm64", [root])


# Drives the macOS installer recipe, which calls /usr/bin and /usr/libexec
# Apple tools by absolute path; there is nothing to run elsewhere.
@unittest.skipUnless(sys.platform == "darwin", "requires macOS installer tools")
class NotarizationHeartbeatTest(unittest.TestCase):
    """The liveness heartbeat around the notarization wait.

    `xcrun notarytool submit --wait` writes its whole poll phase as one
    unterminated line, flushed only at the verdict, and stdio block-buffers
    once stdout is a file. The packaging wrappers also `exec` into this recipe,
    so their name leaves the command line seconds in. Both instruments a
    watcher can reach therefore read "dead" on a healthy run, for the 5-30
    minutes every notarized release spends there — which is how two live
    pipelines were declared dead and hand-"recovered" while still running.

    The heartbeat is the recipe's own signal, and these tests drive the real
    recipe through its real notarize path with a stand-in `xcrun`, so they
    cover the product and not just the helper. Two properties, pulling
    opposite ways: the heartbeat must be VISIBLE mid-flight, and it must not
    weaken the `set -euo pipefail` guarantee that a failed notarization aborts
    before `stapler staple`.
    """

    def _fixture(self, tmp: Path, notary_rc: int, notary_delay: str = "0") -> dict:
        """A minimal signable tree plus a stand-in `xcrun`.

        Returns the argv/env/capture paths for a run that takes the notarytool
        branch (no `$CLI`, so the recipe falls through to notarytool exactly as
        a submodule/standalone consumer does).
        """
        fake_bin = tmp / "bin"
        fake_bin.mkdir()
        staple_capture = tmp / "staple-argv.txt"
        output = tmp / "out"

        def tool(name: str, body: str) -> None:
            path = fake_bin / name
            path.write_text("#!/bin/bash\n" + body, encoding="utf-8")
            path.chmod(0o755)

        tool("mktemp", 'if [[ "$*" == -d ]]; then touch "$TMPDIR/staged"; exec /usr/bin/mktemp -d "$TMPDIR/stage.XXXXXX"; fi\nexec /usr/bin/mktemp "$@"\n')
        tool("codesign", "exit 0\n")
        tool("strip", "exit 0\n")
        tool("dsymutil", 'out=""; want=0\n'
                         'for a in "$@"; do [[ $want == 1 ]] && out="$a"; want=0;'
                         ' [[ "$a" == "-o" ]] && want=1; done\n'
                         'mkdir -p "$out"\n')
        tool("file", 'case "${!#}" in\n'
                     '  */Contents/MacOS/*) echo "Mach-O 64-bit executable";;\n'
                     '  *) /usr/bin/file "$@";;\n'
                     'esac\n')
        # Mirrors the graph test's shim: the recipe runs the real
        # ensure_signing_ready.sh preflight, which reads the keychain search
        # list and refuses to sign if it comes back empty.
        tool("security",
             'if [[ "${1:-}" == "find-identity" ]]; then\n'
             '  echo \'  1) ABC "Developer ID Application: Test (TEAMID0000)"\'\n'
             'elif [[ "${1:-}" == "list-keychains" && "$*" != *" -s "* ]]; then\n'
             '  printf \'    "%s"\\n\' "$PULP_SIGN_KEYCHAIN"\n'
             'fi\n'
             'exit 0\n')
        # Bundle relocation validation is outside what these tests cover.
        tool("python3", f'[[ "$1" == *combined_installer_payload.py ]] && exec {sys.executable} "$@"\nexit 0\n')
        tool("pkgbuild", 'root=""; ident=""; location=""; prev=""\n'
             'for a in "$@"; do\n'
             ' case "$prev" in --root) root="$a";; --identifier) ident="$a";; --install-location) location="$a";; esac\n'
             ' prev="$a"; last="$a"\ndone\n'
             'printf "%s\\n" "$root" "$last" "$ident" "$location" > "$CAPTURE_PKG_COMPONENTS"\n'
             'mkdir -p "$(dirname "$last")"\n: > "$last"\n')
        tool("productbuild", 'last=""; prev=""\nfor a in "$@"; do [[ "$prev" == --distribution ]] && cp "$a" "$CAPTURE_XML"; prev="$a"; last="$a"; done\n'
                             'mkdir -p "$(dirname "$last")"\n: > "$last"\n')
        tool("productsign", 'last=""\nfor a in "$@"; do last="$a"; done\n'
                            'mkdir -p "$(dirname "$last")"\n: > "$last"\n')
        tool("pkgutil", '[[ "${1:-}" == "--expand-full" ]] || exit 2\n'
             'expanded="$3"; [[ ! -e "$expanded" ]] || { echo "destination already exists" >&2; exit 1; }; mkdir -p "$expanded"\n'
             'cp "$CAPTURE_XML" "$expanded/Distribution"\n'
             '{ read -r root; read -r pkg; read -r ident; read -r location; } < "$CAPTURE_PKG_COMPONENTS"\n'
             'component="$expanded/$(basename "$pkg")"; mkdir -p "$component/Payload"\n'
             'cp -Rp "$root"/. "$component/Payload/"\n'
             'printf \'<pkg-info identifier="%s" version="1.2.3" install-location="%s"/>\' "$ident" "$location" > "$component/PackageInfo"\n')
        # The stand-in for Apple. `submit --wait` sleeps (standing in for the
        # dark poll phase), prints what notarytool prints, and exits with the
        # status under test. `staple` records that it ran at all — that record
        # is the whole point of the failure-path test.
        tool("xcrun",
             'case "$1 $2" in\n'
             '  "notarytool submit")\n'
             f'    sleep {notary_delay}\n'
             '    echo "  id: 00000000-0000-0000-0000-000000000000"\n'
             '    echo "notarytool-stderr-marker" >&2\n'
             f'    exit {notary_rc}\n'
             '    ;;\n'
             '  "stapler staple"|"stapler validate")\n'
             '    printf "%s\\n" "$*" >> "$CAPTURE_STAPLE_ARGV"\n'
             '    exit 0\n'
             '    ;;\n'
             'esac\n'
             'exit 0\n')

        bundle = tmp / "Fixture.clap"
        macos = bundle / "Contents" / "MacOS"
        macos.mkdir(parents=True)
        (bundle / "Contents" / "Info.plist").write_text(
            '<?xml version="1.0" encoding="UTF-8"?>\n'
            '<plist version="1.0"><dict>'
            "<key>CFBundleExecutable</key><string>Fixture</string>"
            "</dict></plist>\n", encoding="utf-8"
        )
        executable = macos / "Fixture"
        executable.write_text("#!/bin/bash\nexit 0\n", encoding="utf-8")
        executable.chmod(0o755)

        argv = [
            "/bin/bash", str(SCRIPT),
            "--name", "Fixture",
            "--version", "1.2.3",
            "--sign-identity", "application-fixture",
            "--installer-identity", "installer-fixture",
            "--out", str(output),
            "--plugin", "clap", str(bundle),
        ]
        env = {
            # PULP_CPP is pointed at a path that does not exist so the recipe
            # takes the notarytool fallback, the branch a consumer without a
            # built pulp-cpp always takes.
            "PATH": f"{fake_bin}:/usr/bin:/bin",
            "HOME": str(tmp),
            "TMPDIR": str(tmp),
            "PULP_CPP": str(tmp / "no-such-cli"),
            "CAPTURE_STAPLE_ARGV": str(staple_capture),
            "PULP_NOTARY_KEY_ID": "FIXTUREKEY",
            "PULP_NOTARY_ISSUER_ID": "fixture-issuer",
            "PULP_NOTARY_KEY_PATH": str(tmp / "AuthKey_FIXTUREKEY.p8"),
            "PULP_SIGN_KEYCHAIN": str(tmp / "signing.keychain-db"),
            "PULP_SIGN_KEYCHAIN_PW": "test-keychain-password",
            "PULP_SIGN_P12": str(tmp / "signing.p12"),
            "PULP_SIGN_P12_PW": "test-p12-password",
            "PULP_SIGN_IDENTITY_HASH": "ABC",
            "PULP_NOTARIZE_HEARTBEAT_SECS": "1",
            "CAPTURE_PKG_COMPONENTS": str(tmp / "components.txt"),
            "CAPTURE_XML": str(tmp / "distribution.xml"),
        }
        Path(env["PULP_NOTARY_KEY_PATH"]).touch()
        Path(env["PULP_SIGN_KEYCHAIN"]).touch()
        Path(env["PULP_SIGN_P12"]).touch()
        return {"argv": argv, "env": env, "staple": staple_capture}

    def _run(self, fixture: dict) -> subprocess.CompletedProcess:
        return subprocess.run(
            fixture["argv"], cwd=ROOT, env=fixture["env"], text=True, encoding="utf-8",
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False,
        )

    def test_the_wait_is_observable_while_it_is_still_running(self) -> None:
        """The discriminator notarytool's own output does not provide.

        Read the log MID-FLIGHT, not after: a heartbeat that only appears in
        the final transcript would leave the dark window exactly as it was.
        """
        with tempfile.TemporaryDirectory() as raw:
            tmp = Path(raw)
            fixture = self._fixture(tmp, notary_rc=0, notary_delay="6")
            log = tmp / "run.log"
            with log.open("w", encoding="utf-8") as handle:
                proc = subprocess.Popen(
                    fixture["argv"], cwd=ROOT, env=fixture["env"], text=True, encoding="utf-8",
                    stdout=handle, stderr=subprocess.STDOUT,
                )
                try:
                    beats = 0
                    alive_when_seen = False
                    for _ in range(300):  # up to 30s, well inside the 6s wait
                        time.sleep(0.1)
                        text = log.read_text(encoding="utf-8", errors="replace")
                        if "[heartbeat] notarization in progress" in text:
                            beats = text.count("[heartbeat] notarization in progress")
                            alive_when_seen = proc.poll() is None
                            break
                    # Positive control: a heartbeat seen only after the run
                    # finished would prove nothing about the dark window.
                    self.assertTrue(
                        alive_when_seen,
                        msg="no heartbeat observed while the run was still alive; "
                            f"log so far:\n{log.read_text(encoding='utf-8', errors='replace')}",
                    )
                    self.assertGreaterEqual(beats, 1)
                finally:
                    proc.wait(timeout=120)
            self.assertEqual(proc.returncode, 0, msg=log.read_text(encoding="utf-8", errors="replace"))

    def test_cancelling_before_the_sleep_pid_is_known_signals_only_the_sleep(self) -> None:
        """A TERM can land between `sleep &` and recording its pid.

        A DEBUG trap delivers it exactly there. The driver runs in its own
        session, so a signal to "its process group" reaches nothing else.
        """
        driver = textwrap.dedent("""\
            set -euo pipefail
            . "$1"
            sleep 30 >/dev/null 2>&1 &
            bystander=$!
            inject() {
                [[ "$BASH_COMMAND" == '_hb_sleep_pid=$!' ]] || return 0
                echo injected
                kill -TERM "$(exec sh -c 'echo $PPID')"
            }
            set -T
            trap inject DEBUG
            pulp_run_with_heartbeat wait 30 sleep 2
            trap - DEBUG
            kill -0 "$bystander"
            kill "$bystander"
            echo survived
            """)
        result = subprocess.run(
            ["/bin/bash", "-c", driver, "driver",
             str(SCRIPT.parent / "lib" / "heartbeat_wait.sh")],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, encoding="utf-8",
            start_new_session=True, check=False,
            # An orphaned 30s sleep would keep the pipe open past this.
            timeout=15,
        )
        self.assertIn("injected", result.stdout)
        self.assertIn("survived", result.stdout)
        self.assertEqual(result.returncode, 0, msg=result.stdout)

    def test_a_wait_shorter_than_one_interval_emits_no_heartbeat(self) -> None:
        """Negative control for the test above.

        If a heartbeat line appeared here too, that test would be asserting a
        constant rather than measuring the wait.
        """
        with tempfile.TemporaryDirectory() as raw:
            tmp = Path(raw)
            fixture = self._fixture(tmp, notary_rc=0, notary_delay="0")
            fixture["env"]["PULP_NOTARIZE_HEARTBEAT_SECS"] = "30"
            result = self._run(fixture)
            self.assertEqual(result.returncode, 0, msg=result.stdout)
            self.assertNotIn("[heartbeat]", result.stdout)

    def test_a_successful_notarization_staples_and_keeps_notarytool_output(self) -> None:
        """The success path, plus the output a human reads to check on Apple.

        Wrapping the wait must not swallow notarytool's own stdout/stderr —
        the submission ID is what someone uses to query Apple by hand, and
        losing it would trade one dark instrument for another.
        """
        with tempfile.TemporaryDirectory() as raw:
            tmp = Path(raw)
            fixture = self._fixture(tmp, notary_rc=0)
            result = self._run(fixture)
            self.assertEqual(result.returncode, 0, msg=result.stdout)
            self.assertIn("id: 00000000-0000-0000-0000-000000000000", result.stdout)
            self.assertIn("notarytool-stderr-marker", result.stdout)
            self.assertIn("stapler staple", fixture["staple"].read_text(encoding="utf-8"))
            self.assertIn("OK \u2192", result.stdout)

    def test_a_failed_notarization_never_reaches_stapler_staple(self) -> None:
        """The guarantee the heartbeat must not weaken.

        An un-notarized .pkg that reached staple/validate/"OK \u2192" would look
        finished and be rejected by Gatekeeper on the user's machine. The
        recipe's own history has that incident: a failing `$CLI ship notarize`
        under `set -e` once left exactly such a package.
        """
        with tempfile.TemporaryDirectory() as raw:
            tmp = Path(raw)
            fixture = self._fixture(tmp, notary_rc=4)
            result = self._run(fixture)
            self.assertNotEqual(result.returncode, 0, msg=result.stdout)
            self.assertFalse(
                fixture["staple"].exists(),
                msg=f"stapler ran after a failed notarization:\n{result.stdout}",
            )
            self.assertNotIn("OK \u2192", result.stdout)


# Drives the macOS installer recipe, which calls /usr/bin and /usr/libexec
# Apple tools by absolute path; there is nothing to run elsewhere.
@unittest.skipUnless(sys.platform == "darwin", "requires macOS installer tools")
class CombinedInstallerTest(unittest.TestCase):
    def test_bundle_staging_excludes_appledouble_metadata(self) -> None:
        """All pkgbuild roots must omit resource forks and Finder sidecars.

        `pkgbuild` serializes source metadata as AppleDouble `._*` payload
        members. The release path stages plugins, apps, and generic content,
        so each copy must use `ditto --norsrc`.
        """
        script = SCRIPT.read_text(encoding="utf-8")
        self.assertIn('ditto --norsrc "$b" "$dest"', script)
        self.assertIn('ditto --norsrc "$p" "$app_dest"', script)
        self.assertIn('ditto --norsrc "$src/." "$r$dest/"', script)
        self.assertIn('xattr -rc "$b"', script)
        self.assertIn('xattr -rc "$r$dest"', script)
        self.assertIn('APPLEDOUBLE_FILTER_ARGS=', script)
        self.assertIn('pkgbuild --root "$plugin_root"', script)
        self.assertNotIn('pkgbuild --component "$p"', script)
        self.assertNotIn('cp -R "$p" "$r/Applications/"', script)
        self.assertNotIn('cp -R "$src/." "$r$dest/"', script)

    def test_release_inputs_are_frozen_before_provider_verification(self) -> None:
        script = SCRIPT.read_text(encoding="utf-8")
        self.assertLess(script.index("stage_distribution_inputs\n\n# Verify"),
                        script.index("verify-vellum-provider"))
        self.assertIn('${C_SRC[@]+"${C_SRC[@]}"}', script)
        self.assertIn('COMPONENTS+=("$f" "com.pulp.$NAME.$cid.pkg" "$cid" "$plugin_root")', script)
        self.assertEqual(script.count('COMPONENTS+=("$f" "com.pulp.$NAME.$id.pkg" "$id" "$r")'), 2)
        self.assertLess(script.index('combined_installer_payload.py" freeze'), script.index('productbuild --distribution'))
        self.assertIn('combined_installer_payload.py" verify-snapshot', script)

    def test_named_macho_requires_readable_load_commands(self) -> None:
        plugins = [("Fixture (Pulp)", "au")]
        self._run_installer(plugins, macho_plugins=True, keep_symbols=True)
        self._run_installer(plugins, macho_plugins=True, keep_symbols=True,
                            fail_otool=True, expect_success=False,
                            refused_after_verification=True)
        self.assertIn("otool -l could not read", self._last_installer_output)

    def _write_tool(self, directory: Path, name: str, body: str) -> None:
        path = directory / name
        path.write_text("#!/bin/bash\nset -euo pipefail\n" + body, encoding="utf-8")
        path.chmod(0o755)

    def _run_installer(
        self,
        plugins: list[tuple[str, str]],
        apps: list[tuple[str, str]] | None = None,
        grouped_apps: list[tuple[str, str, str]] | None = None,
        product_titles: list[tuple[str, str]] | None = None,
        scripted_apps: set[str] | None = None,
        scripted_plugins: set[tuple[str, str]] | None = None,
        architectures: str | None = None,
        d15_fixture: str | None = None,
        dev_shared_fixture: str | None = None,
        expect_success: bool = True,
        analyze_omits_relocatable: bool = False,
        embed_framework_in: str | None = None,
        embed_helper_in: str | None = None,
        legacy_evidence: bool = False,
        unsigned_bundles: set[str] | None = None,
        refused_after_verification: bool = False,
        payload_gate_failure: bool = False,
        payload_mode: str = "match",
        metadata_sidecars: bool = False,
        newline_sidecar: bool = False,
        wraptool: str = "pass",
        allow_unverified_aax_wrap: bool = False,
        macho_plugins: bool = False,
        fail_otool: bool = False,
        keep_symbols: bool = False,
        provider_mutation: bool = False,
        signing_mutation: bool = False,
        content_provider: str = "",
        content_destination: str = "/Library/Samples",
        real_archive: bool = False,
        signed_payload_manifest: bool = False,
    ) -> tuple[str, str]:
        with tempfile.TemporaryDirectory() as raw_tmp:
            tmp = Path(raw_tmp)
            fake_bin = tmp / "bin"
            fake_bin.mkdir()
            if fail_otool:
                self._write_tool(fake_bin, "otool", 'echo "fixture load-command error" >&2\nexit 2\n')
            capture = tmp / "distribution.xml"
            relocation_capture = tmp / "app-relocation.txt"
            pkg_argv_capture = tmp / "pkgbuild-argv.txt"
            codesign_argv_capture = tmp / "codesign-argv.txt"
            productbuild_argv_capture = tmp / "productbuild-argv.txt"
            productsign_argv_capture = tmp / "productsign-argv.txt"
            wraptool_argv_capture = tmp / "wraptool-argv.txt"
            strip_argv_capture = tmp / "strip-argv.txt"
            symbol_order_capture = tmp / "symbol-order.txt"
            pkg_components_capture = tmp / "pkgbuild-components.txt"
            output = tmp / "out"
            signed_manifest = tmp / "proof" / "signed-payload.json"
            wraptool_path = tmp / "pace" / "wraptool"
            if wraptool != "absent":
                wraptool_path.parent.mkdir()
                wraptool_path.write_text(
                    "#!/bin/bash\n"
                    'printf "%s\\n" "$*" >> "$CAPTURE_WRAPTOOL_ARGV"\n'
                    + ("[[ \"$1\" == verify ]] && echo 'The binary was signed, but not wrapped.'\nexit 0\n" if wraptool == "pass"
                       else '[[ "$1" == verify ]] && { echo "wrap invalid" >&2; exit 1; }\nexit 0\n'),
                    encoding="utf-8",
                )
                wraptool_path.chmod(0o755)

            self._write_tool(fake_bin, "mktemp",
                             'if [[ "$*" == -d ]]; then touch "$TMPDIR/staged"; exec /usr/bin/mktemp -d "$TMPDIR/stage.XXXXXX"; fi\nexec /usr/bin/mktemp "$@"\n')
            # `codesign --verify` passes for every bundle except those named
            # in UNSIGNED_BUNDLES (space-separated bundle leaf names), which
            # models a bundle that never went through a signing step.
            self._write_tool(
                fake_bin,
                "codesign",
                'printf "%s\\n" "$*" >> "$CAPTURE_CODESIGN_ARGV"\n'
                'if [[ "$*" == *--verify* ]]; then\n'
                '  for leaf in ${UNSIGNED_BUNDLES:-}; do\n'
                '    [[ "$*" == *"/$leaf"* ]] && exit 1\n'
                '  done\n'
                'fi\n'
                'if [[ ${SIGNING_MUTATION:-} == 1 && "$*" == *--force* && "${!#}" == */libvellum-gpu.dylib ]]; then\n'
                '  printf signed >> "${!#}"\n'
                'fi\n'
                'exit 0\n',
            )
            self._write_tool(
                fake_bin,
                "file",
                'case "${!#}" in\n'
                '  */Contents/MacOS/*|*/Autoupdate) echo "Mach-O 64-bit executable";;\n'
                '  *) /usr/bin/file "$@";;\n'
                'esac\n',
            )
            self._write_tool(
                fake_bin,
                "security",
                'if [[ "${1:-}" == "find-identity" ]]; then\n'
                '  echo \'  1) ABC "Developer ID Application: Test (TEAMID0000)"\'\n'
                'elif [[ "${1:-}" == "list-keychains" && "$*" != *" -s "* ]]; then\n'
                '  printf \'    "%s"\\n\' "$PULP_SIGN_KEYCHAIN"\n'
                'fi\n'
                "exit 0\n",
            )
            self._write_tool(
                fake_bin,
                "python3",
                "# Bundle relocation validation is outside this graph test.\n"
                f'[[ "$1" == *combined_installer_payload.py ]] && exec {sys.executable} "$PAYLOAD_LAUNCHER" "$@"\nexit 0\n',
            )
            launcher = tmp / "payload-launcher.py"
            launcher.write_text(
                "import os, pathlib, runpy, sys\n"
                "original_open = pathlib.Path.open\n"
                "def checked_open(path, *args, **kwargs):\n"
                "    if os.environ.get('PAYLOAD_MODE') == 'read_failure' and path.name == 'faceplate.svg':\n"
                "        raise OSError('injected sidecar read failure')\n"
                "    return original_open(path, *args, **kwargs)\n"
                "pathlib.Path.open = checked_open\n"
                "sys.argv.pop(0)\n"
                "sys.path.insert(0, str(pathlib.Path(sys.argv[0]).parent))\n"
                "if sys.argv[1] == 'verify-vellum-provider' and 'FIXTURE_LOCK' in os.environ:\n"
                "    sys.argv[2] = os.environ['FIXTURE_LOCK']\n"
                "mode = os.environ.get('PAYLOAD_MODE')\n"
                "if sys.argv[1] == 'verify-vellum-provider' and mode == 'aax_final_copy':\n"
                "    for src in sys.argv[5:]:\n"
                "        if 'root-plugin-0-aax' in src:\n"
                "            for provider in pathlib.Path(src).rglob('libvellum-gpu.dylib'):\n"
                "                provider.write_bytes(b'changed during final copy')\n"
                "if sys.argv[1] == 'verify-snapshot' and mode == 'tampered_sidecar':\n"
                "    pathlib.Path(sys.argv[sys.argv.index('--manifest') + 1]).write_text('{}')\n"
                "try:\n"
                "    runpy.run_path(sys.argv[0], run_name='__main__')\n"
                "except SystemExit as error:\n"
                "    if error.code not in (None, 0): raise\n"
                "if sys.argv[1] == 'freeze' and mode == 'mutated_stage_and_archive':\n"
                "    (pathlib.Path(sys.argv[-1]) / 'after-freeze').write_bytes(b'added')\n"
                "counter = pathlib.Path(os.environ['HOME']) / 'provider-scans'\n"
                "if sys.argv[1] == 'verify-vellum-provider':\n"
                "    with counter.open('a') as f: f.write('1')\n"
                "if sys.argv[1] == 'verify-vellum-provider' and (os.environ.get('PROVIDER_MUTATION') == '1'\n"
                "    or (mode == 'aax_after_shared' and counter.read_text() == '11')):\n"
                "    for root in sys.argv[5:]:\n"
                "        for provider in pathlib.Path(root).rglob('libvellum-gpu.dylib'):\n"
                "            provider.write_bytes(b'changed after verification')\n",
                encoding="utf-8",
            )
            self._write_tool(
                fake_bin, "shasum",
                'if [[ "$PAYLOAD_MODE" == read_failure && "${!#}" == *faceplate.svg ]]; then\n'
                '  echo "injected sidecar read failure" >&2; exit 2\n'
                'fi\nexec /usr/bin/shasum "$@"\n',
            )
            self._write_tool(
                fake_bin,
                "pkgbuild",
                'printf "BEGIN\\n" >> "$CAPTURE_PKG_ARGV"\n'
                'printf "%s\\n" "$@" >> "$CAPTURE_PKG_ARGV"\n'
                'last=""\nident=""\nlocation=""\nprev=""\nanalyze=0\nroot=""\ncomponent_plist=""\nwant_root=0\nwant_component_plist=0\n'
                'for arg in "$@"; do\n'
                '  case "$prev" in --identifier) ident="$arg";; --install-location) location="$arg";; esac\n'
                '  prev="$arg"\n'
                '  if [[ "$want_root" == 1 ]]; then root="$arg"; want_root=0; fi\n'
                '  if [[ "$want_component_plist" == 1 ]]; then component_plist="$arg"; want_component_plist=0; fi\n'
                '  [[ "$arg" == "--root" ]] && want_root=1\n'
                '  [[ "$arg" == "--analyze" ]] && analyze=1\n'
                '  [[ "$arg" == "--component-plist" ]] && want_component_plist=1\n'
                '  last="$arg"\n'
                'done\n'
                'if [[ "$analyze" == 1 ]]; then\n'
                '  cat > "$last" <<\'PLIST\'\n'
                '<?xml version="1.0" encoding="UTF-8"?>\n'
                '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
                '"http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
                '<plist version="1.0"><array><dict>\n'
                '<key>BundleIsRelocatable</key><true/>\n'
                '<key>RootRelativeBundlePath</key><string>Applications/Fixture.app</string>\n'
                '</dict><dict>\n'
                '<key>BundleIsRelocatable</key><true/>\n'
                '<key>RootRelativeBundlePath</key>'
                '<string>Applications/Fixture.app/Contents/Helpers/Helper.app</string>\n'
                '</dict></array></plist>\n'
                'PLIST\n'
                # macOS 27 pkgbuild --analyze writes no BundleIsRelocatable key.
                'if [[ "${ANALYZE_OMITS_RELOCATABLE:-0}" == 1 ]]; then\n'
                '  /usr/libexec/PlistBuddy -c "Delete :0:BundleIsRelocatable" "$last"\n'
                '  /usr/libexec/PlistBuddy -c "Delete :1:BundleIsRelocatable" "$last"\n'
                'fi\n'
                '  exit 0\n'
                'fi\n'
                'if [[ -n "$component_plist" ]]; then\n'
                '  /usr/libexec/PlistBuddy -c "Print :0:BundleIsRelocatable" '
                '"$component_plist" >> "$CAPTURE_APP_RELOCATION"\n'
                '  /usr/libexec/PlistBuddy -c "Print :1:BundleIsRelocatable" '
                '"$component_plist" >> "$CAPTURE_APP_RELOCATION"\n'
                'fi\n'
                'if [[ -n "$root" && -n "${CAPTURE_PKG_COMPONENTS:-}" ]]; then\n'
                '  printf "%s\\n" "$root" "$last" "$ident" "$location" >> "$CAPTURE_PKG_COMPONENTS"\n'
                'fi\n'
                'mkdir -p "$(dirname "$last")"\n: > "$last"\n',
            )
            self._write_tool(
                fake_bin,
                "productbuild",
                'distribution=""\nlast=""\nwant_distribution=0\n'
                'for arg in "$@"; do\n'
                '  if [[ "$want_distribution" == 1 ]]; then distribution="$arg"; want_distribution=0; fi\n'
                '  [[ "$arg" == "--distribution" ]] && want_distribution=1\n'
                '  last="$arg"\n'
                'done\n'
                'printf "%s\\n" "$*" >> "$CAPTURE_PRODUCTBUILD_ARGV"\n'
                'cp "$distribution" "$CAPTURE_XML"\n'
                'mkdir -p "$(dirname "$last")"\n: > "$last"\n',
            )
            self._write_tool(
                fake_bin,
                "productsign",
                'printf "%s\\n" "$*" >> "$CAPTURE_PRODUCTSIGN_ARGV"\n'
                'last=""\nfor arg in "$@"; do last="$arg"; done\n'
                'mkdir -p "$(dirname "$last")"\n: > "$last"\n',
            )
            # Keep the paths passed to pkgbuild --root underneath each Payload,
            # just as pkgutil --expand-full does for a real product archive.
            self._write_tool(
                fake_bin,
                "pkgutil",
                '[[ "${1:-}" == "--expand-full" ]] || exit 2\n'
                'archive="$2"; expanded="$3"; [[ ! -e "$expanded" ]] || { echo "destination already exists" >&2; exit 1; }; mkdir -p "$expanded"\n'
                'cp "$CAPTURE_XML" "$expanded/Distribution"\n'
                'idx=0\n'
                'while IFS= read -r root && IFS= read -r pkg && IFS= read -r ident && IFS= read -r location; do\n'
                '  component="$expanded/$(basename "$pkg")"\n'
                '  payload="$component/Payload"\n'
                '  mkdir -p "$payload"\n'
                '  cp -Rp "$root"/. "$payload/"\n'
                '  printf \'<pkg-info identifier="%s" version="1.2.3" install-location="%s"/>\' "$ident" "$location" > "$component/PackageInfo"\n'
                '  find "$payload" -type f \\( -name "._*" -o -name .DS_Store \\) -delete\n'
                '  root="$(find "$payload" -type d \\( -name "*.component" -o -name "*.clap" -o -name "*.vst3" -o -name "*.aaxplugin" -o -name "*.app" \\) -print -quit)"\n'
                '  [[ -n "$root" ]] || { idx=$((idx+1)); continue; }\n'
                '  bundle="$(basename "$root")"\n'
                "  exec_name=\"$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' \"$root/Contents/Info.plist\")\"\n"
                '  if [[ "$idx" == 0 ]]; then\n'
                '    case "${PAYLOAD_MODE:-match}" in\n'
                '      extra_component) cp -Rp "$component" "$expanded/unexpected.pkg";;\n'
                '      new_empty_directory) mkdir "$payload/new";;\n'
                '      changed_directory_mode) chmod 0701 "$root/Contents";;\n'
                '      missing) rm "$root/Contents/MacOS/$exec_name";;\n'
                '      misplaced) mv "$root" "$payload/$bundle";;\n'
                '      stale) printf "stale payload\\n" > "$root/Contents/MacOS/$exec_name";;\n'
                '      stale_asset) printf "<svg data-fixture=\\"stale\\"/>\\n" > "$root/Contents/Resources/faceplate.svg";;\n'
                '      wrong_component) mv "$component" "$expanded/unrelated.pkg";;\n'
                '      wrong_identifier) sed -i "" "s/$ident/another.identifier/g" "$component/PackageInfo";;\n'
                '      missing_outline) sed -E -i "" \'s|<line choice="[^"]*"/>||\' "$expanded/Distribution";;\n'
                '      wrong_location) sed -i "" \'s|install-location="/"|install-location="/elsewhere"|\' "$component/PackageInfo";;\n'
                '      wrong_reference) sed -i "" "s|>$(basename "$pkg")<|>unrelated.pkg<|g" "$expanded/Distribution";;\n'
                '      embedded_reference) sed -i "" "s|>$(basename "$pkg")<|>#$(basename "$pkg")<|g" "$expanded/Distribution";;\n'
                '      embedded_wrong_reference) sed -i "" "s|>$(basename "$pkg")<|>#unrelated.pkg<|g" "$expanded/Distribution";;\n'
                '      linked_directory) mv "$payload" "$component/actual"; ln -s actual "$payload";;\n'
                '      no_execute) chmod a-x "$root/Contents/MacOS/$exec_name";;\n'
                '      missing_link) rm "$root/Contents/Frameworks/Sparkle.framework/Versions/Current";;\n'
                '      changed_link) ln -snf Elsewhere "$root/Contents/Frameworks/Sparkle.framework/Versions/Current";;\n'
                '    esac\n'
                '  fi\n'
                '  idx=$((idx+1))\n'
                'done < "$CAPTURE_PKG_COMPONENTS"\n'
                'if [[ "$PAYLOAD_MODE" == overlapping_component ]]; then\n'
                '  target="$expanded/Woodwind.app.pkg/Payload/Library/Audio/Plug-Ins/CLAP"\n'
                '  mkdir -p "$target"\n'
                '  cp -Rp "$expanded/Kick.clap.pkg/Payload/Library/Audio/Plug-Ins/CLAP/Kick.clap" "$target/"\n'
                '  printf "stale overwrite\\n" > "$target/Kick.clap/Contents/MacOS/Kick"\n'
                'elif [[ "$PAYLOAD_MODE" == overlapping_app ]]; then\n'
                '  target="$expanded/Kick.clap.pkg/Payload/Applications"\n'
                '  mkdir -p "$target"\n'
                '  cp -Rp "$expanded/Woodwind.app.pkg/Payload/Applications/Woodwind.app" "$target/"\n'
                '  printf "stale overwrite\\n" > "$target/Woodwind.app/Contents/MacOS/Woodwind"\n'
                'elif [[ "$PAYLOAD_MODE" == overlapping_ancestor ]]; then\n'
                '  ln -s /missing "$expanded/Woodwind.app.pkg/Payload/Library"\n'
                'fi\n',
            )

            # Records each strip and marks the file it was given, so a case can
            # tell which copy of a module was stripped.
            self._write_tool(
                fake_bin,
                "strip",
                'printf "%s\\n" "$*" >> "$CAPTURE_STRIP_ARGV"\n'
                'last=""\nfor arg in "$@"; do last="$arg"; done\n'
                'printf "strip %s\\n" "$last" >> "$CAPTURE_SYMBOL_ORDER"\n'
                'printf "stripped" >> "$last"\n',
            )
            # Records the executable each dSYM is made from, in the same log as
            # the strips, and creates the -o bundle.
            self._write_tool(
                fake_bin,
                "dsymutil",
                'out=""\nwant=0\n'
                'for arg in "$@"; do\n'
                '  if [[ "$want" == 1 ]]; then out="$arg"; want=0; fi\n'
                '  [[ "$arg" == "-o" ]] && want=1\n'
                'done\n'
                'printf "dsymutil %s -> %s\\n" "$1" "$out" >> "$CAPTURE_SYMBOL_ORDER"\n'
                'mkdir -p "$out/Contents/Resources/DWARF"\n',
            )

            args = [
                "/bin/bash",
                str(SCRIPT),
                "--name",
                "Fixture",
                "--version",
                "1.2.3",
                "--sign-identity",
                "application-fixture",
                "--installer-identity",
                "installer-fixture",
                "--out",
                str(output),
                "--no-notarize",
            ]
            if allow_unverified_aax_wrap:
                args.append("--allow-unverified-aax-wrap")
            if keep_symbols:
                args.append("--keep-symbols")
            if signed_payload_manifest:
                args.extend(("--signed-payload-manifest", str(signed_manifest)))
            if architectures:
                args.extend(("--architectures", architectures))
            plugin_bundles: list[Path] = []
            for plugin_name, kind in plugins:
                suffix = {"au": "component", "vst3": "vst3", "clap": "clap",
                          "aax": "aaxplugin"}[kind]
                bundle = tmp / f"{plugin_name}.{suffix}"
                macos = bundle / "Contents" / "MacOS"
                macos.mkdir(parents=True)
                (bundle / "Contents" / "Info.plist").write_text(
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                    "<plist version=\"1.0\"><dict>"
                    f"<key>CFBundleExecutable</key><string>{plugin_name}</string>"
                    "</dict></plist>\n", encoding="utf-8"
                )
                executable = macos / plugin_name
                if macho_plugins:
                    # Any real Mach-O will do; the fake strip only marks it.
                    executable.write_bytes(Path("/usr/bin/true").read_bytes())
                else:
                    executable.write_text("fixture executable\n", encoding="utf-8")
                executable.chmod(0o755)
                resources = bundle / "Contents" / "Resources"
                resources.mkdir(parents=True)
                (resources / "faceplate.svg").write_text(
                    "<svg data-fixture=\"fresh\"/>\n", encoding="utf-8"
                )
                if d15_fixture and not plugin_bundles:
                    if d15_fixture == "file":
                        (macos / "libvellum-gpu.dylib").write_bytes(
                            b"D15 fixture\n"
                        )
                    elif d15_fixture == "sidecar-symlink":
                        provider = tmp / "provider-libvellum-gpu.dylib"
                        provider.write_bytes(b"D15 fixture\n")
                        (macos / "libvellum-gpu.dylib").symlink_to(provider)
                    elif d15_fixture == "bundle-symlink":
                        (macos / "libvellum-gpu.dylib").write_bytes(
                            b"D15 fixture\n"
                        )
                        real_bundle = tmp / f"real-{bundle.name}"
                        bundle.rename(real_bundle)
                        bundle.symlink_to(real_bundle, target_is_directory=True)
                    elif d15_fixture.startswith("frameworks-"):
                        provider = bundle / "Contents" / "Frameworks" / "libvellum-gpu.dylib"
                        provider.parent.mkdir(parents=True)
                        provider.write_bytes(
                            b"D15 fixture\n" if d15_fixture in
                            ("frameworks-d15", "frameworks-forged") else b"Vellum provider fixture\n")
                        if d15_fixture == "frameworks-symlink":
                            target = tmp / "outside-provider.dylib"
                            provider.rename(target)
                            provider.symlink_to(target)
                        if d15_fixture == "frameworks-extra":
                            other = bundle / "Contents" / "lib" / provider.name
                            other.parent.mkdir()
                            other.write_bytes(b"D15 fixture\n")
                    else:
                        raise AssertionError(f"unknown D15 fixture: {d15_fixture}")
                if dev_shared_fixture and not plugin_bundles:
                    if dev_shared_fixture == "module":
                        # A dev-shared module names the runtime in a load command.
                        executable.write_bytes(
                            b"\xcf\xfa\xed\xfe fixture LC_LOAD_DYLIB "
                            b"@rpath/libpulp-dev-shared-ui.1.11.0.dylib\0"
                        )
                    elif dev_shared_fixture == "runtime":
                        frameworks = bundle / "Contents" / "Frameworks"
                        frameworks.mkdir(parents=True)
                        (frameworks / "libpulp-dev-shared-ui.1.11.0.dylib").write_bytes(
                            b"\xcf\xfa\xed\xfe fixture LC_ID_DYLIB "
                            b"@rpath/libpulp-dev-shared-ui.1.11.0.dylib\0"
                        )
                    else:
                        raise AssertionError(
                            f"unknown dev-shared fixture: {dev_shared_fixture}")
                # The build writes control evidence to Contents/Resources;
                # legacy_evidence models a bundle from an SDK that wrote it
                # beside the binary.
                evidence_dir = macos if legacy_evidence else bundle / "Contents" / "Resources"
                evidence_dir.mkdir(parents=True, exist_ok=True)
                for evidence_name in (
                    f"{plugin_name}.inspector-capabilities.json",
                    f"{plugin_name}.{kind}.control-shipping.json",
                    f"{plugin_name}.{kind}.control-shipping-report.json",
                ):
                    (evidence_dir / evidence_name).write_text("{}\n", encoding="utf-8")
                plugin_bundles.append(bundle)
                args.extend(("--plugin", kind, str(bundle)))
                if (plugin_name, kind) in (scripted_plugins or set()):
                    scripts = tmp / f"{plugin_name}-{kind}-scripts"
                    scripts.mkdir()
                    hook = scripts / "postinstall"
                    hook.write_text("#!/bin/bash\nexit 0\n", encoding="utf-8")
                    hook.chmod(0o755)
                    args.extend(("--plugin-scripts", kind, plugin_name, str(scripts)))
            def make_app(app_name: str) -> Path:
                bundle = tmp / f"{app_name}.app"
                contents = bundle / "Contents"
                macos = contents / "MacOS"
                macos.mkdir(parents=True)
                (contents / "Info.plist").write_bytes(plistlib.dumps({"CFBundleExecutable": app_name}))
                binary = macos / app_name
                binary.write_bytes(b"#!/bin/bash\nexit 0\n")
                binary.chmod(0o755)
                return bundle

            for title, app_name in apps or []:
                bundle = make_app(app_name)
                if embed_framework_in == app_name:
                    # Sparkle 2's on-disk shape: a versioned framework whose
                    # Versions/B carries helper code that must be signed first.
                    fw = bundle / "Contents" / "Frameworks" / "Sparkle.framework"
                    vb = fw / "Versions" / "B"
                    (vb / "XPCServices" / "Downloader.xpc" / "Contents").mkdir(parents=True)
                    (vb / "Updater.app" / "Contents" / "MacOS").mkdir(parents=True)
                    for exe in (vb / "Sparkle", vb / "Autoupdate"):
                        exe.write_text("fixture\n", encoding="utf-8")
                        exe.chmod(0o755)
                    (fw / "Versions" / "Current").symlink_to("B")
                if embed_helper_in == app_name:
                    helper = bundle / "Contents" / "Helpers" / "Capture Helper.app" / "Contents" / "MacOS"
                    helper.mkdir(parents=True)
                    executable = helper / "Capture Helper"
                    executable.write_text("fixture helper\n", encoding="utf-8")
                    executable.chmod(0o755)
                    (helper / "libcapture.dylib").write_bytes(b"fixture dylib\n")
                args.extend(("--app", title, str(bundle)))
                if title in (scripted_apps or set()):
                    scripts = tmp / f"{title}-scripts"
                    scripts.mkdir()
                    hook = scripts / "postinstall"
                    hook.write_text("#!/bin/bash\nexit 0\n", encoding="utf-8")
                    hook.chmod(0o755)
                    args.extend(("--app-scripts", title, str(scripts)))
            # Apps nested under a product group, which are also forced on.
            for group, title, app_name in grouped_apps or []:
                bundle = make_app(app_name)
                args.extend(("--app-for", group, title, str(bundle)))
                if title in (scripted_apps or set()):
                    scripts = tmp / f"{title}-scripts"
                    scripts.mkdir()
                    hook = scripts / "postinstall"
                    hook.write_text("#!/bin/bash\nexit 0\n", encoding="utf-8")
                    hook.chmod(0o755)
                    args.extend(("--app-scripts", title, str(scripts)))
            for bundle_name, title in product_titles or []:
                args.extend(("--product-title", bundle_name, title))

            if content_provider:
                content = tmp / "content"
                content.mkdir()
                make_app("Payload").rename(content / "Payload.app")
                resources = content / "Payload.app/Contents/Resources"
                resources.mkdir()
                (resources / "faceplate.svg").write_bytes(b"<svg/>")
                provider = content / "Payload.app/Contents/Frameworks/libvellum-gpu.dylib"
                provider.parent.mkdir(parents=True)
                provider.write_bytes(b"Vellum provider fixture\n" if content_provider in ("pinned", "inside", "duplicate")
                                     else b"unpinned content provider")
                if content_provider == "inside":
                    content_destination = "/Applications/Payload.app"
                    content = content / "Payload.app"
                args.extend(("--content", "Samples", "Samples", content_destination, str(content)))
                if content_provider == "duplicate":
                    args.extend(("--content", "Other", "Other", content_destination, str(content)))
            if signing_mutation:
                for app in tmp.glob("*.app"):
                    provider = app / "Contents/Frameworks/libvellum-gpu.dylib"
                    provider.parent.mkdir(parents=True, exist_ok=True)
                    provider.write_bytes(b"Vellum provider fixture\n")

            for bundle in tmp.glob("*.*"):
                if not (bundle / "Contents").is_dir():
                    continue
                if metadata_sidecars:
                    (bundle / "Contents" / ".DS_Store").write_bytes(b"Finder metadata")
                    (bundle / "Contents" / "._sidecar").write_bytes(b"AppleDouble")
                if newline_sidecar:
                    (bundle / "Contents" / "line\nbreak.txt").write_bytes(b"literal filename")

            env = {
                "PATH": f"{fake_bin}:/usr/bin:/bin",
                "HOME": str(tmp),
                "TMPDIR": str(tmp),
                "CAPTURE_XML": str(capture),
                "CAPTURE_APP_RELOCATION": str(relocation_capture),
                "CAPTURE_PKG_ARGV": str(pkg_argv_capture),
                "CAPTURE_CODESIGN_ARGV": str(codesign_argv_capture),
                "CAPTURE_PRODUCTBUILD_ARGV": str(productbuild_argv_capture),
                "CAPTURE_PRODUCTSIGN_ARGV": str(productsign_argv_capture),
                "PULP_SIGN_KEYCHAIN": str(tmp / "signing.keychain-db"),
                "PULP_SIGN_KEYCHAIN_PW": "test-keychain-password",
                "PULP_SIGN_P12": str(tmp / "signing.p12"),
                "PULP_SIGN_P12_PW": "test-p12-password",
                "PULP_SIGN_IDENTITY_HASH": "ABC",
                "ANALYZE_OMITS_RELOCATABLE": "1" if analyze_omits_relocatable else "0",
                "UNSIGNED_BUNDLES": " ".join(sorted(unsigned_bundles or set())),
                "PAYLOAD_MODE": payload_mode,
                "PROVIDER_MUTATION": "1" if provider_mutation else "0",
                "SIGNING_MUTATION": "1" if signing_mutation else "0",
                "PAYLOAD_LAUNCHER": str(launcher),
                # A fake PACE wraptool, so no test depends on PACE's tooling:
                # "pass" verifies every bundle, "fail" rejects every bundle,
                # and "absent" names a path that does not exist.
                "PULP_AAX_WRAPTOOL": str(wraptool_path),
                "CAPTURE_WRAPTOOL_ARGV": str(wraptool_argv_capture),
                "CAPTURE_STRIP_ARGV": str(strip_argv_capture),
                "CAPTURE_SYMBOL_ORDER": str(symbol_order_capture),
                "CAPTURE_PKG_COMPONENTS": str(pkg_components_capture),
            }
            if d15_fixture and d15_fixture.startswith("frameworks-"):
                tag = "v1.2.3"
                archive_digest = "a" * 64
                sdk_root = tmp / ".local/share/pulp/vellum"
                staged = staged_sdk_root(sdk_root / tag, tag)
                source = staged / "sdk/lib/libvellum-gpu.dylib"
                source.parent.mkdir(parents=True)
                source.write_bytes(b"Vellum provider fixture\n")
                source.chmod(0o755)
                manifest = manifest_bytes(staged, archive_digest)
                lock = tmp / "pulp.lock"
                lock_data = {
                    "schema": "pulp.lock.v2",
                    "vellum": {
                        "tag": tag,
                        "sha": "b" * 40,
                        "sdk": {"darwin-arm64": {
                            "url": "https://example.invalid/vellum-sdk.tar.gz",
                            "digest": archive_digest,
                            "manifest_digest": hashlib.sha256(manifest).hexdigest(),
                        }},
                        "gpu_runtime": {"darwin-arm64": {"digest": "c" * 64}},
                    },
                    "render_toolchain": {"lock_digest": "d" * 64},
                }
                if d15_fixture == "frameworks-invalid-provenance":
                    del lock_data["render_toolchain"]
                lock.write_text(json.dumps(lock_data), encoding="utf-8")
                env["FIXTURE_LOCK"] = str(lock)
                args.extend(("--architectures", "arm64"))
                if d15_fixture == "frameworks-forged":
                    source.write_bytes(b"D15 fixture\n")
                    manifest = manifest_bytes(staged, archive_digest)
                if d15_fixture != "frameworks-missing":
                    (staged / MANIFEST_NAME).write_bytes(manifest)
            if real_archive:
                # Only the archive tools are real. Signing stays stubbed out.
                self._write_tool(fake_bin, "pkgbuild", 'exec /usr/bin/pkgbuild "$@"\n')
                self._write_tool(fake_bin, "productbuild",
                                 '[[ "$1" == "--distribution" ]] || exit 2\n'
                                 'cp "$2" "$CAPTURE_XML"\nexec /usr/bin/productbuild "$@"\n')
                self._write_tool(fake_bin, "pkgutil", 'exec /usr/sbin/pkgutil "$@"\n')
            Path(env["PULP_SIGN_KEYCHAIN"]).touch()
            Path(env["PULP_SIGN_P12"]).touch()
            completed = subprocess.run(
                args,
                cwd=ROOT,
                env=env,
                text=True,
                encoding="utf-8",
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                check=False,
            )
            if signing_mutation:
                self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
                self.assertIn("libvellum-gpu.dylib", codesign_argv_capture.read_text(encoding="utf-8"))
                for provider in tmp.glob("*/Contents/Frameworks/libvellum-gpu.dylib"):
                    self.assertEqual(provider.read_bytes(), b"Vellum provider fixture\n")
                pkg_components_capture.unlink(missing_ok=True)
                completed = subprocess.run(args, cwd=ROOT, env=env, text=True,
                                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, encoding="utf-8", check=False)
            self._last_staged = output.exists() or (tmp / "staged").exists()
            self._last_published = signed_manifest.exists() or (output / "Fixture-1.2.3.pkg").exists()
            self._last_pkgbuild_called = pkg_argv_capture.exists()
            self._last_returncode = completed.returncode
            self._last_installer_output = completed.stdout + completed.stderr
            self._last_wraptool_argv = (
                wraptool_argv_capture.read_text(encoding="utf-8")
                if wraptool_argv_capture.is_file()
                else ""
            )
            if not expect_success:
                self.assertNotEqual(completed.returncode, 0)
                # A refusal that follows a verification step has, by design,
                # already run `codesign --verify`; only a pre-signing refusal
                # (D15, legacy evidence) must leave every release tool unrun.
                if refused_after_verification:
                    if payload_gate_failure:
                        self.assertTrue(productbuild_argv_capture.exists())
                    else:
                        self.assertFalse(productbuild_argv_capture.exists())
                    self.assertFalse(productsign_argv_capture.exists())
                    return completed.stdout + completed.stderr, ""
                for forbidden_capture in (
                    codesign_argv_capture,
                    pkg_argv_capture,
                    productbuild_argv_capture,
                    productsign_argv_capture,
                ):
                    self.assertFalse(
                        forbidden_capture.exists(),
                        f"release tool ran before D15 rejection: {forbidden_capture}",
                    )
                return completed.stdout + completed.stderr, ""
            self.assertEqual(
                completed.returncode,
                0,
                msg=f"stdout:\n{completed.stdout}\nstderr:\n{completed.stderr}",
            )
            self.assertTrue(
                capture.is_file(),
                msg=f"stdout:\n{completed.stdout}\nstderr:\n{completed.stderr}",
            )
            relocation = (
                relocation_capture.read_text(encoding="utf-8")
                if relocation_capture.is_file()
                else ""
            )
            self._last_pkgbuild_argv = (
                pkg_argv_capture.read_text(encoding="utf-8") if pkg_argv_capture.is_file() else ""
            )
            self._last_codesign_argv = (
                codesign_argv_capture.read_text(encoding="utf-8")
                if codesign_argv_capture.is_file()
                else ""
            )
            self._last_productbuild_argv = (
                productbuild_argv_capture.read_text(encoding="utf-8")
                if productbuild_argv_capture.is_file()
                else ""
            )
            self._last_productsign_argv = (
                productsign_argv_capture.read_text(encoding="utf-8")
                if productsign_argv_capture.is_file()
                else ""
            )
            self._last_plugin_evidence_in_resources = all(
                not list((bundle / "Contents" / "MacOS").glob("*.json"))
                and len(list((bundle / "Contents" / "Resources").glob("*.json"))) == 3
                for bundle in plugin_bundles
            )
            self._last_plugin_main_paths = [
                str(bundle / "Contents" / "MacOS" / bundle.stem)
                for bundle in plugin_bundles
            ]
            self._last_strip_argv = (
                strip_argv_capture.read_text(encoding="utf-8") if strip_argv_capture.is_file() else ""
            )
            self._last_symbol_order = (
                symbol_order_capture.read_text(encoding="utf-8")
                if symbol_order_capture.is_file() else ""
            )
            self._last_output_dir = output
            self._last_signed_payload_manifest = (
                json.loads(signed_manifest.read_text(encoding="utf-8"))
                if signed_manifest.is_file() else None
            )
            self._last_plugin_mains_unmodified = all(
                not (bundle / "Contents" / "MacOS" / bundle.stem)
                .read_bytes().endswith(b"stripped")
                for bundle in plugin_bundles
            )
            return capture.read_text(encoding="utf-8"), relocation

    @unittest.skipUnless(sys.platform == "darwin", "requires macOS package tools")
    def test_real_unsigned_mixed_and_content_only_archives_match_signed_stage(self) -> None:
        for plugins in ([], [("Product One", "clap"), ("Product Two", "au")]):
            with self.subTest(plugins=plugins):
                self._run_installer(plugins, d15_fixture="frameworks-provider", content_provider="inside",
                                    signed_payload_manifest=True, real_archive=True)
                paths = self._last_signed_payload_manifest["payload"]
                self.assertIn("Applications/Payload.app/Contents/Frameworks/libvellum-gpu.dylib", paths)
                if plugins:
                    self.assertIn("Library/Audio/Plug-Ins/CLAP/Product One.clap/Contents/MacOS/Product One", paths)
                self.assertTrue(self._last_published)

    def test_content_destination_forms_the_bundle_in_both_discovery_passes(self) -> None:
        for plugins in ([], [("Provider", "clap")]):
            with self.subTest(plugins=plugins):
                self._run_installer(plugins, d15_fixture="frameworks-provider", content_provider="inside",
                                    signed_payload_manifest=True)
                self.assertIn("Applications/Payload.app/Contents/Frameworks/libvellum-gpu.dylib",
                              self._last_signed_payload_manifest["payload"])

    def test_content_escape_refused_before_staging(self) -> None:
        for dest in ("relative", "/Library/../escape", "//server", "/Library//test",
                     "/Library/./test", "/Library/\ntest", ""):
            with self.subTest(dest=dest):
                output, _ = self._run_installer([], content_provider="pinned",
                                                content_destination=dest, expect_success=False)
                self.assertIn("invalid content install destination", output)
                self.assertFalse(self._last_staged)

    def test_aax_mutation_after_shared_provider_checks_is_refused_before_pkgbuild(self) -> None:
        for mode in ("aax_after_shared", "aax_final_copy"):
            with self.subTest(mode=mode):
                output, _ = self._run_installer([("Wrapped", "aax")], d15_fixture="frameworks-provider",
                                                payload_mode=mode, expect_success=False,
                                                refused_after_verification=True)
                self.assertIn("does not match the pinned SDK", output)
                self.assertIn("verify", self._last_wraptool_argv)
                self.assertFalse(self._last_pkgbuild_called)

    def test_duplicate_content_paths_fail_even_without_public_manifest(self) -> None:
        for requested in (False, True):
            output, _ = self._run_installer([], d15_fixture="frameworks-provider",
                                            content_provider="duplicate", expect_success=False,
                                            signed_payload_manifest=requested, refused_after_verification=True)
            self.assertIn("overlap", output)

    def test_content_archive_mapping_modes_and_snapshot_are_bound(self) -> None:
        for mode, detail in (
                ("missing_outline", "choice/reference mismatch"),
                ("wrong_reference", "choice/reference mismatch"),
                ("wrong_identifier", "identity/install-location mismatch"),
                ("stale_asset", "differs from frozen root"),
                ("extra_component", "component inventory"),
                ("new_empty_directory", "differs from frozen root"),
                ("changed_directory_mode", "differs from frozen root"),
                ("no_execute", "differs from frozen root"),
                ("mutated_stage_and_archive", "differs from frozen root"),
                ("tampered_sidecar", "manifest does not match")):
            with self.subTest(mode=mode):
                output, _ = self._run_installer([], d15_fixture="frameworks-provider",
                                                content_provider="inside", payload_mode=mode,
                                                signed_payload_manifest=True,
                                                expect_success=False, refused_after_verification=True,
                                                payload_gate_failure=True)
                self.assertIn(detail, output)
                self.assertFalse(self._last_published)

    def test_development_vellum_runtime_is_rejected_before_signing(self) -> None:
        for fixture in ("file", "sidecar-symlink", "bundle-symlink"):
            with self.subTest(fixture=fixture):
                output, _ = self._run_installer(
                    [("GpuAudio", "clap")],
                    d15_fixture=fixture,
                    expect_success=False,
                )
                self.assertIn("development-only Vellum D15", output)

    def test_provider_change_during_staging_is_rejected(self) -> None:
        for kind in ("au", "vst3", "clap", "aax"):
            with self.subTest(kind=kind):
                output, _ = self._run_installer(
                    [("Provider", kind)], d15_fixture="frameworks-provider",
                    provider_mutation=True, expect_success=False,
                )
                self.assertIn("does not match the pinned SDK", output)

    def test_content_provider_is_verified_before_signing(self) -> None:
        self._run_installer(
            [("Provider", "clap")], d15_fixture="frameworks-provider", content_provider="pinned",
        )
        output, _ = self._run_installer(
            [("Provider", "clap")], d15_fixture="frameworks-provider",
            content_provider="unpinned", expect_success=False,
        )
        self.assertIn("does not match the pinned SDK", output)

    def test_signing_private_providers_allows_packaging_retry(self) -> None:
        for keep_symbols in (False, True):
            with self.subTest(keep_symbols=keep_symbols):
                self._run_installer(
                    [("Provider", "clap")], apps=[("Editor", "Editor")],
                    d15_fixture="frameworks-provider", signing_mutation=True,
                    keep_symbols=keep_symbols,
                )

    def test_vellum_ui_provider_in_frameworks_is_allowed(self) -> None:
        output, _ = self._run_installer(
            [("VellumProvider", "clap")],
            d15_fixture="frameworks-provider",
        )
        self.assertNotIn("development-only Vellum D15", output)

    def test_unverified_vellum_ui_provider_is_rejected_before_signing(self) -> None:
        for fixture, diagnostic in (
            ("frameworks-d15", "does not match the pinned SDK"),
            ("frameworks-missing", "missing pinned Vellum SDK manifest"),
            ("frameworks-forged", "manifest does not match pulp.lock"),
            ("frameworks-invalid-provenance", "invalid Vellum release provenance"),
            ("frameworks-symlink", "unexpected Vellum UI provider path"),
            ("frameworks-extra", "unexpected Vellum UI provider path"),
        ):
            with self.subTest(fixture=fixture):
                output, _ = self._run_installer(
                    [("VellumProvider", "clap")], d15_fixture=fixture, expect_success=False,
                )
                self.assertIn(diagnostic, output)

    def test_dev_shared_build_is_rejected_before_signing(self) -> None:
        for fixture in ("module", "runtime"):
            with self.subTest(fixture=fixture):
                output, _ = self._run_installer(
                    [("FastGain", "vst3")],
                    dev_shared_fixture=fixture,
                    expect_success=False,
                )
                # expect_success=False also asserts that no signing tool ran.
                self.assertIn("development-only dev-shared build", output)
                self.assertIn("FastGain", output)

    def test_control_evidence_beside_the_binary_is_refused_before_signing(self) -> None:
        output, _ = self._run_installer(
            [("Kick", "clap")], legacy_evidence=True, expect_success=False)
        # expect_success=False also asserts that no signing tool ran.
        self.assertIn("carries control evidence outside Resources", output)

    def test_the_product_archive_is_signed_by_productsign_not_productbuild(
        self,
    ) -> None:
        """The dedicated signing keychain authorizes the Developer ID Installer
        key for productsign, not productbuild. `productbuild --sign` is
        therefore denied and, headless, returns CSSMERR_CSP_USER_CANCELED after
        every bundle has already been signed."""
        self._run_installer([("Kick", "au")])
        self.assertNotIn(
            "--sign",
            self._last_productbuild_argv,
            msg="productbuild must build the product archive UNSIGNED",
        )
        self.assertIn(
            "installer-fixture",
            self._last_productsign_argv,
            msg="productsign must sign the archive with the installer identity",
        )
        self.assertIn(
            "--keychain",
            self._last_productsign_argv,
            msg="productsign must use the exact unattended signing keychain",
        )

    def test_product_payload_hash_matches_the_signed_source_bundle(self) -> None:
        """The happy path proves the package contains the exact build output."""
        self._run_installer([("Kick", "clap")])
        self.assertIn(
            "verified packaged payload: Kick.clap/Kick sha256=",
            self._last_installer_output,
        )

    def test_optional_signed_payload_manifest_is_written_from_private_roots(self) -> None:
        self._run_installer([("Kick", "clap")], signed_payload_manifest=True)
        self.assertEqual(self._last_signed_payload_manifest["schema"],
                         payload.SIGNED_PAYLOAD_MANIFEST_SCHEMA)
        paths = self._last_signed_payload_manifest["payload"]
        self.assertIn("Library/Audio/Plug-Ins/CLAP/Kick.clap/Contents/MacOS/Kick", paths)
        self.assertEqual(paths["Library/Audio/Plug-Ins/CLAP/Kick.clap/Contents/MacOS/Kick"][0],
                         "file")

    def test_component_identity_and_install_root_are_bound(self) -> None:
        for mode in ("wrong_component", "wrong_identifier", "wrong_location", "wrong_reference", "embedded_wrong_reference", "missing_outline"):
            for app in (False, True):
                with self.subTest(mode=mode, app=app):
                    self._run_installer(plugins=[] if app else [("Kick", "clap")],
                              apps=[("Standalone", "Woodwind")] if app else [],
                              payload_mode=mode, expect_success=False,
                              refused_after_verification=True, payload_gate_failure=True)

    def test_embedded_component_reference_matches_exact_filename(self) -> None:
        self._run_installer(plugins=[("Kick", "clap")], payload_mode="embedded_reference")
        self._run_installer(plugins=[], apps=[("Standalone", "Woodwind")],
                            payload_mode="embedded_reference")

    def test_option_like_executable_names_cannot_bypass_component_checks(self) -> None:
        for name in ("--help", "-h", "-Synth"):
            with self.subTest(name=name):
                self._run_installer(plugins=[(name, "clap")])
                self._run_installer(
                    plugins=[(name, "clap")], payload_mode="wrong_identifier",
                    expect_success=False, refused_after_verification=True,
                    payload_gate_failure=True,
                )

    def test_another_component_cannot_overwrite_a_verified_bundle(self) -> None:
        for mode in ("overlapping_component", "overlapping_app", "overlapping_ancestor"):
            with self.subTest(mode=mode):
                output, _ = self._run_installer(
                    plugins=[("Kick", "clap")], apps=[("Standalone", "Woodwind")],
                    payload_mode=mode, expect_success=False,
                    refused_after_verification=True, payload_gate_failure=True,
                )
                self.assertIn("another component overwrites verified payload", output)

    def test_filesystem_shape_and_modes_are_bound(self) -> None:
        for mode in ("linked_directory", "no_execute", "missing_link", "changed_link"):
            with self.subTest(mode=mode):
                self._run_installer(plugins=[], apps=[("Standalone", "Woodwind")],
                          embed_framework_in="Woodwind", payload_mode=mode,
                          expect_success=False, refused_after_verification=True,
                          payload_gate_failure=True)

    def test_excluded_metadata_is_tolerated_for_plugins_and_apps(self) -> None:
        self._run_installer(plugins=[("Kick", "clap")], apps=[("Standalone", "Woodwind")],
                  metadata_sidecars=True)

    def test_sidecar_read_failure_prevents_productsign(self) -> None:
        output, _ = self._run_installer(
            plugins=[("Kick", "clap")], payload_mode="read_failure",
            expect_success=False, refused_after_verification=True,
        )
        self.assertIn("injected sidecar read failure", output)

    def test_literal_pattern_and_newline_names_are_preserved(self) -> None:
        self._run_installer(plugins=[("Lead[1]", "clap")], apps=[("Standalone", "App[1]")],
                  newline_sidecar=True)

    def test_stale_product_payload_is_rejected_before_productsign(self) -> None:
        output, _ = self._run_installer(
            [("Kick", "clap")],
            payload_mode="stale",
            expect_success=False,
            refused_after_verification=True,
            payload_gate_failure=True,
        )
        self.assertIn("packaged payload hash mismatch", output)

    def test_stale_sidecar_asset_is_rejected_before_productsign(self) -> None:
        """A stale faceplate/resource cannot hide behind a fresh executable."""
        output, _ = self._run_installer(
            [("Kick", "clap")],
            payload_mode="stale_asset",
            expect_success=False,
            refused_after_verification=True,
            payload_gate_failure=True,
        )
        self.assertIn("packaged bundle digest mismatch", output)

    def test_missing_product_payload_is_rejected_before_productsign(self) -> None:
        output, _ = self._run_installer(
            [("Kick", "clap")],
            payload_mode="missing",
            expect_success=False,
            refused_after_verification=True,
            payload_gate_failure=True,
        )
        self.assertIn("packaged payload verification", output)

    def test_identical_payload_at_wrong_install_path_is_rejected(self) -> None:
        output, _ = self._run_installer(
            [("Kick", "clap")],
            payload_mode="misplaced",
            expect_success=False,
            refused_after_verification=True,
            payload_gate_failure=True,
        )
        self.assertIn("packaged payload verification", output)

    def test_stale_standalone_is_rejected_before_productsign(self) -> None:
        output, _ = self._run_installer(
            [],
            apps=[("Woodwind", "Woodwind")],
            payload_mode="stale",
            expect_success=False,
            refused_after_verification=True,
            payload_gate_failure=True,
        )
        self.assertIn("packaged payload hash mismatch for Woodwind.app/Woodwind", output)

    def test_multi_plugin_packages_are_unique_and_grouped_by_plugin(self) -> None:
        xml, _ = self._run_installer(
            [("Kick", "au"), ("Kick", "clap"),
             ("Snare", "au"), ("Snare", "clap")]
        )

        for choice in ("plugin-0-au", "plugin-0-clap",
                       "plugin-1-au", "plugin-1-clap"):
            self.assertEqual(xml.count(f'choice id="{choice}"'), 1)
            self.assertIn(f'com.pulp.Fixture.{choice}.pkg', xml)
        for package in ("Kick.au.pkg", "Kick.clap.pkg",
                        "Snare.au.pkg", "Snare.clap.pkg"):
            self.assertEqual(xml.count(package), 1)
        self.assertIn('<line choice="plugin-0">', xml)
        self.assertIn('<line choice="plugin-1">', xml)
        self.assertIn('<line choice="plugin-0-au"/>', xml)
        self.assertIn('<line choice="plugin-1-au"/>', xml)

    def test_single_plugin_keeps_a_flat_format_outline(self) -> None:
        xml, _ = self._run_installer([("Kick", "au"), ("Kick", "clap")])

        self.assertNotIn('choice="plugin-0">', xml)
        self.assertIn('<line choice="plugin-0-au"/>', xml)
        self.assertIn('<line choice="plugin-0-clap"/>', xml)
        self.assertTrue(self._last_plugin_evidence_in_resources)
        for main_path in self._last_plugin_main_paths:
            self.assertFalse(any(
                line.endswith(main_path)
                for line in self._last_codesign_argv.splitlines()
            ))

    def test_plugins_ship_a_stripped_copy_signed_after_stripping(self) -> None:
        self._run_installer([("Kick", "au"), ("Kick", "clap")], macho_plugins=True)

        strips = self._last_strip_argv.splitlines()
        self.assertEqual(len(strips), 2, msg=self._last_strip_argv)
        for line in strips:
            self.assertTrue(line.startswith("-x "), msg=line)
        # The build output is never modified; the staged copy is what is
        # stripped, signed and packaged.
        self.assertTrue(self._last_plugin_mains_unmodified)
        for bundle in ("Kick.component", "Kick.clap"):
            staged = [l for l in strips if "/plugins/" in l and f"/{bundle}/" in l]
            self.assertEqual(len(staged), 1, msg=self._last_strip_argv)
            staged_bundle = staged[0].removeprefix("-x ").split(f"/{bundle}/")[0] + f"/{bundle}"
            self.assertTrue(any(
                line.rstrip().endswith(staged_bundle)
                for line in self._last_codesign_argv.splitlines()
                if "--verify" not in line
            ), msg=self._last_codesign_argv)
            pkg_args = self._last_pkgbuild_argv.splitlines()
            root_args = [i for i, arg in enumerate(pkg_args) if arg == "--root"]
            self.assertTrue(root_args, msg=self._last_pkgbuild_argv)
            self.assertTrue(
                any("root-plugin-" in pkg_args[i + 1] for i in root_args),
                msg=self._last_pkgbuild_argv,
            )

    def test_a_dsym_of_the_unstripped_module_is_written_before_stripping(self) -> None:
        self._run_installer([("Kick", "au"), ("Kick", "clap")], macho_plugins=True)

        order = self._last_symbol_order.splitlines()
        for kind, bundle in (("au", "Kick.component"), ("clap", "Kick.clap")):
            dsym_at = [i for i, l in enumerate(order)
                       if l.startswith("dsymutil ") and f"/{bundle}/" in l]
            strip_at = [i for i, l in enumerate(order)
                        if l.startswith("strip ") and f"/{bundle}/" in l]
            self.assertEqual(len(dsym_at), 1, msg=self._last_symbol_order)
            self.assertEqual(len(strip_at), 1, msg=self._last_symbol_order)
            # Made from the build output, which still has its symbols, and
            # before the staged copy is stripped.
            self.assertLess(dsym_at[0], strip_at[0], msg=self._last_symbol_order)
            # dSYM input is the frozen private copy, never the caller-owned
            # build output. The copy is made before strip/sign so retries can
            # safely reuse the original artifact.
            self.assertIn("/input/plugins/", order[dsym_at[0]].split(" -> ")[0])
            dsym = self._last_output_dir / "symbols" / kind / f"{bundle}.dSYM"
            self.assertTrue(order[dsym_at[0]].endswith(str(dsym)), msg=order[dsym_at[0]])

    def test_keep_symbols_ships_the_build_output_unstripped(self) -> None:
        self._run_installer([("Kick", "au")], macho_plugins=True, keep_symbols=True)

        self.assertEqual(self._last_strip_argv, "")
        self.assertEqual(self._last_symbol_order, "")
        self.assertNotIn("/plugins/", self._last_pkgbuild_argv)

    def test_distinct_names_with_the_same_lossy_slug_do_not_collide(self) -> None:
        xml, _ = self._run_installer([("Foo-Bar", "au"), ("Foo Bar", "au")])

        self.assertIn('choice id="plugin-0-au"', xml)
        self.assertIn('choice id="plugin-1-au"', xml)
        self.assertIn('title="Foo-Bar"', xml)
        self.assertIn('title="Foo Bar"', xml)

    def test_a_products_standalone_nests_in_its_group_and_cannot_be_deselected(
            self) -> None:
        # A user thinks in products — "Kelvin, and which formats of it" — not in
        # a flat list where the same plugin appears once as a format group and
        # again as an app under a different name. The standalone also carries
        # the uninstaller, so a user who deselects it installs plugins they
        # cannot later remove; the row is shown but its checkbox is refused.
        xml, _ = self._run_installer(
            [("Kelvin", "au"), ("Kelvin", "vst3"), ("Lattice", "au")],
            grouped_apps=[("Kelvin", "Standalone app", "Kelvin")],
            product_titles=[("Kelvin", "Kelvin \u2014 instrument")],
        )
        # The display title replaces the bundle name on the group.
        self.assertIn('title="Kelvin \u2014 instrument"', xml)
        # The app choice is nested inside the group, not at the top level.
        group = re.search(
            r'<line choice="plugin-0">(.*?)</line>', xml, re.S)
        self.assertIsNotNone(group)
        self.assertIn("standalone-app", group.group(1))
        # And it is forced on.
        choice = re.search(
            r'<choice id="standalone-app"[^>]*>', xml)
        self.assertIsNotNone(choice)
        self.assertIn('enabled="false"', choice.group(0))
        self.assertIn('selected="true"', choice.group(0))

    def test_embedded_frameworks_are_signed_inside_out_before_the_app(self) -> None:
        self._run_installer([], [("Standalone app", "Fixture")],
                            embed_framework_in="Fixture")
        lines = self._last_codesign_argv.splitlines()

        def index_of(suffix: str) -> int:
            hits = [i for i, line in enumerate(lines)
                    if line.startswith("--force") and line.endswith(suffix)]
            self.assertTrue(hits, f"never signed: {suffix}\n" + "\n".join(lines))
            return hits[0]

        xpc = index_of("XPCServices/Downloader.xpc")
        updater = index_of("Updater.app")
        helper = index_of("Versions/Current/Autoupdate")
        framework = index_of("Frameworks/Sparkle.framework")
        app = index_of("Fixture.app")
        self.assertLess(max(xpc, updater, helper), framework)
        self.assertLess(framework, app)
        for i in (xpc, updater, helper, framework):
            self.assertIn("--options runtime --timestamp", lines[i])
            self.assertIn("-s application-fixture", lines[i])
        # An XPC service keeps its own entitlements through the re-sign.
        self.assertIn("--preserve-metadata=entitlements", lines[xpc])
        # The framework's own binary is sealed with the framework, never alone.
        self.assertFalse(any(line.endswith("Versions/Current/Sparkle") for line in lines))

    def test_contents_helpers_are_signed_before_the_containing_app(self) -> None:
        self._run_installer([], [("Fixture standalone", "Fixture")],
                            embed_helper_in="Fixture")
        lines = self._last_codesign_argv.splitlines()

        def index_of(suffix: str) -> int:
            hits = [i for i, line in enumerate(lines)
                    if line.startswith("--force") and line.endswith(suffix)]
            self.assertTrue(hits, f"never signed: {suffix}\n" + "\n".join(lines))
            return hits[0]

        helper = index_of("Contents/Helpers/Capture Helper.app/Contents/MacOS/Capture Helper")
        helper_dylib = index_of("Contents/Helpers/Capture Helper.app/Contents/MacOS/libcapture.dylib")
        app = index_of("Fixture.app")
        self.assertLess(helper_dylib, app)
        self.assertLess(helper, app)
        self.assertIn("--options runtime --timestamp", lines[helper])
        self.assertIn("--options runtime --timestamp", lines[helper_dylib])

    def test_apps_are_pinned_to_applications_instead_of_relocated(self) -> None:
        xml, relocation = self._run_installer(
            [], [("Fixture standalone", "Fixture")]
        )

        self.assertIn("Fixture.app.pkg", xml)
        self.assertEqual(relocation.splitlines(), ["false", "false"])

    def test_apps_are_pinned_when_analyze_omits_the_relocatable_key(self) -> None:
        # macOS 27 pkgbuild --analyze no longer writes BundleIsRelocatable, so
        # the pin must add the key to every component rather than only set it.
        xml, relocation = self._run_installer(
            [], [("Fixture standalone", "Fixture")],
            analyze_omits_relocatable=True,
        )

        self.assertIn("Fixture.app.pkg", xml)
        self.assertEqual(relocation.splitlines(), ["false", "false"])

    def test_an_app_component_passes_scripts_without_distribution_javascript(self) -> None:
        xml, relocation = self._run_installer(
            [],
            [("Forge Modular", "Forge Modular")],
            scripted_apps={"Forge Modular"},
        )

        argv = self._last_pkgbuild_argv.splitlines()
        self.assertIn("--scripts", argv)
        scripts_dir = argv[argv.index("--scripts") + 1]
        self.assertTrue(scripts_dir.endswith("/Forge Modular-scripts"), scripts_dir)
        self.assertNotIn("Modular-scripts", argv)
        self.assertIn('require-scripts="false"', xml)
        self.assertEqual(relocation.splitlines(), ["false", "false"])

    def test_an_app_without_scripts_keeps_scripts_disabled(self) -> None:
        xml, _ = self._run_installer([], [("Fixture", "Fixture")])

        self.assertNotIn("--scripts", self._last_pkgbuild_argv.splitlines())
        self.assertIn('require-scripts="false"', xml)

    def test_plugin_scripts_attach_only_to_the_selected_format(self) -> None:
        self._run_installer(
            [("Forge Modular", "au"), ("Forge Modular", "vst3")],
            scripted_plugins={("Forge Modular", "au")},
        )

        # Each pkgbuild invocation is framed by BEGIN in the capture. The AU
        # component carries the registrar-refresh hook; the VST3 component does
        # not, so selecting only VST3 never kills an unrelated AU registrar.
        invocations = self._last_pkgbuild_argv.split("BEGIN\n")[1:]
        plugin_invocations = [
            invocation for invocation in invocations
            if "root-plugin-" in invocation
        ]
        self.assertEqual(len(plugin_invocations), 2)
        self.assertIn("--scripts", plugin_invocations[0])
        self.assertNotIn("--scripts", plugin_invocations[1])

    def test_an_aax_plugin_is_a_pro_tools_choice_and_is_never_re_signed(self) -> None:
        xml, _ = self._run_installer(
            [("Kick", "au"), ("Kick", "aax")]
        )

        # Its own selectable format row, installed where Pro Tools scans.
        self.assertEqual(xml.count('choice id="plugin-0-aax"'), 1)
        self.assertIn('title="AAX" description="Pro Tools"', xml)
        self.assertIn("Kick.aax.pkg", xml)
        self.assertIn("--install-location\n/\n", self._last_pkgbuild_argv)
        self.assertIn("root-plugin-0-aax", self._last_pkgbuild_argv)
        # wraptool already wrapped and sealed the bundle; a `codesign --force`
        # here would strip that wrap, so the only codesign call that names the
        # AAX is the verification. The AU beside it is still deep-signed.
        aax_lines = [
            line for line in self._last_codesign_argv.splitlines()
            if "Kick.aaxplugin" in line
        ]
        self.assertTrue(aax_lines)
        for line in aax_lines:
            self.assertIn("--verify", line)
            self.assertNotIn("--force", line)
        self.assertTrue(any(
            "--force" in line and "Kick.component" in line
            for line in self._last_codesign_argv.splitlines()
        ))

    def test_an_aax_that_fails_wraptool_verify_refuses_the_package(self) -> None:
        output, _ = self._run_installer(
            [("Kick", "aax")],
            wraptool="fail",
            expect_success=False,
            refused_after_verification=True,
        )
        self.assertEqual(self._last_returncode, 2)
        self.assertIn("is not a PACE-signed AAX. Run tools/scripts/sign_aax.sh", output)
        self.assertIn("reserved for private test packages", output)
        self.assertIn("verify -i", self._last_wraptool_argv)
        self.assertIn("Kick.aaxplugin", self._last_wraptool_argv)

    def test_control_an_aax_that_passes_wraptool_verify_is_packaged(self) -> None:
        xml, _ = self._run_installer([("Kick", "aax")], wraptool="pass")
        self.assertEqual(self._last_returncode, 0)
        self.assertIn('choice id="plugin-0-aax"', xml)
        self.assertIn("verify -i", self._last_wraptool_argv)

    def test_an_aax_without_wraptool_refuses_the_package_by_default(self) -> None:
        output, _ = self._run_installer(
            [("Kick", "aax")],
            wraptool="absent",
            expect_success=False,
            refused_after_verification=True,
        )
        self.assertEqual(self._last_returncode, 2)
        self.assertIn("wraptool is unavailable. Run tools/scripts/sign_aax.sh", output)

    def test_an_aax_without_wraptool_is_packaged_only_when_explicitly_allowed(self) -> None:
        xml, _ = self._run_installer(
            [("Kick", "aax")], wraptool="absent", allow_unverified_aax_wrap=True,
        )
        self.assertEqual(self._last_returncode, 0)
        self.assertIn('choice id="plugin-0-aax"', xml)

    def test_an_unwrapped_aax_does_not_invoke_installed_wraptool(self) -> None:
        xml, _ = self._run_installer(
            [("Kick", "aax")], wraptool="fail", allow_unverified_aax_wrap=True,
        )
        self.assertIn('choice id="plugin-0-aax"', xml)
        self.assertFalse(self._last_wraptool_argv)
        self.assertIn("--verify --deep --strict", self._last_codesign_argv)

    def test_an_unsigned_aax_plugin_refuses_the_package_even_with_opt_in(self) -> None:
        output, _ = self._run_installer(
            [("Kick", "aax")],
            unsigned_bundles={"Kick.aaxplugin"},
            allow_unverified_aax_wrap=True,
            expect_success=False,
            refused_after_verification=True,
        )

        self.assertEqual(self._last_returncode, 2)
        self.assertIn("missing or invalid Apple signature", output)
        self.assertFalse(self._last_wraptool_argv)

    def test_intel_installer_declares_x86_64_host_support(self) -> None:
        xml, _ = self._run_installer([], [("Fixture", "Fixture")],
                                     architectures="x86_64")

        self.assertIn('hostArchitectures="x86_64"', xml)


def _test_ids(suite: unittest.TestSuite) -> list[str]:
    ids: list[str] = []
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            ids.extend(_test_ids(item))
        else:
            ids.append(item.id())
    return ids


def _run_parallel() -> int:
    """Run isolated installer cases concurrently to keep the graph test short.

    Every case creates its own temporary toolchain and payload tree, so process
    workers preserve the same coverage while avoiding a serial minute-long
    queue of shell packaging invocations. A worker re-enters this file with a
    fixed list of test IDs and therefore uses unittest's normal failure output.
    """
    suite = unittest.defaultTestLoader.loadTestsFromModule(sys.modules[__name__])
    ids = [test_id.removeprefix("__main__.") for test_id in _test_ids(suite)]
    jobs = max(1, min(4, int(os.environ.get("PULP_COMBINED_INSTALLER_JOBS", "4"))))
    chunks = [ids[index::jobs] for index in range(jobs) if ids[index::jobs]]
    env = {**os.environ, "PULP_COMBINED_INSTALLER_WORKER": "1", "PYTHONIOENCODING": "utf-8"}

    def run_chunk(chunk: list[str]) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, __file__, *chunk], cwd=ROOT, env=env,
            encoding="utf-8", stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            check=False,
        )

    with concurrent.futures.ThreadPoolExecutor(max_workers=len(chunks)) as pool:
        results = list(pool.map(run_chunk, chunks))
    for result in results:
        if result.stdout:
            print(result.stdout, end="")
    return 0 if all(result.returncode == 0 for result in results) else 1


if __name__ == "__main__":
    if os.environ.get("PULP_COMBINED_INSTALLER_WORKER") == "1":
        unittest.main()
    raise SystemExit(_run_parallel())
