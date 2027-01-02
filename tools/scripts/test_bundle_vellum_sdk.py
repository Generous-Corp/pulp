#!/usr/bin/env python3
import hashlib
import io
import json
import os
import shutil
import tarfile
import tempfile
import unittest
import unittest.mock
from pathlib import Path, PureWindowsPath
import sys

sys.path.insert(0, str(Path(__file__).parent))
import bundle_vellum_sdk as bundle


class BundleVellumSdkTests(unittest.TestCase):
    def test_locked_sdk_refuses_repeated_lock_keys(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "pulp.lock"
            path.write_text(
                '{"schema": "pulp.lock.v2", "vellum": {"tag": "v1.0.0", "sdk": '
                '{"darwin-arm64": {"digest": "a", "digest": "b"}}}}',
                encoding="utf-8",
            )
            with self.assertRaisesRegex(ValueError, "repeated JSON key"):
                bundle.locked_sdk(path, "darwin-arm64")

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.integration = self.root / "integrations"
        (self.integration / "pulp-vellum").mkdir(parents=True)
        (self.integration / "pulp-vellum" / "bridge.hpp").write_text("bridge\n", encoding="utf-8")
        source = self.root / "source"
        (source / "sdk" / "share" / "doc" / "Vellum").mkdir(parents=True)
        (source / "sdk" / "lib").mkdir()
        (source / "sdk" / "share" / "doc" / "Vellum" / "NOTICE.md").write_text("Vellum notice\n", encoding="utf-8")
        (source / "sdk" / "lib" / "libvellum-gpu.dylib").write_bytes(b"gpu")
        # The Vellum CLI and its tooling sit beside sdk/ in a release archive.
        (source / "vellum_cli.py").write_text("print('vellum')\n", encoding="utf-8")
        (source / "node" / "bin").mkdir(parents=True)
        (source / "node" / "bin" / "node").write_bytes(b"node")
        self.archive = self.root / "vellum-sdk-0.2.0-darwin-arm64.tar.gz"
        with tarfile.open(self.archive, "w:gz") as tar:
            for name in ("sdk", "vellum_cli.py", "node"):
                tar.add(source / name, arcname=name)
        digest = hashlib.sha256(self.archive.read_bytes()).hexdigest()
        self.lock = self.root / "pulp.lock"
        self.manifest_digest = bundle.archive_manifest_digest(self.archive, digest)
        self.lock.write_text(json.dumps({"schema": "pulp.lock.v2", "vellum": {"tag": "v0.2.0",
            "sdk": {"darwin-arm64": {"digest": digest,
                                                    "manifest_digest": self.manifest_digest,
                                                    "url": "https://example.invalid/vellum-sdk.tar.gz"}}}}),
                             encoding="utf-8")

    def tearDown(self):
        self.tmp.cleanup()

    def test_matching_digest_stages_sdk_integrations_and_notice(self):
        prefix = self.root / "prefix"
        staged = bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                               archive=self.archive, archive_dir=None, integrations=self.integration)
        self.assertTrue((staged / "sdk" / "lib" / "libvellum-gpu.dylib").is_file())
        self.assertTrue((prefix / "share/pulp/integrations/pulp-vellum/bridge.hpp").is_file())
        self.assertIn("## Vellum SDK", (prefix / "NOTICE.md").read_text(encoding="utf-8"))

    def test_the_staged_manifest_is_the_one_the_lock_anchors(self):
        prefix = self.root / "prefix"
        staged = bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                               archive=self.archive, archive_dir=None, integrations=self.integration)
        self.assertEqual(bundle.file_sha256(staged / bundle.MANIFEST_NAME), self.manifest_digest)

    @unittest.skipUnless(os.name == "posix", "Unix file modes")
    def test_a_staging_passes_its_own_check_whatever_the_umask(self):
        # Ubuntu gives a normal user umask 002, which makes new files writable by their group.
        digest = json.loads(self.lock.read_text(encoding="utf-8"))["vellum"]["sdk"]["darwin-arm64"]["digest"]
        for mask in (0o002, 0o000, 0o077):
            with self.subTest(umask=f"{mask:03o}"):
                original = os.umask(mask)
                try:
                    staged = bundle.bundle(lock_path=self.lock, prefix=self.root / f"prefix-{mask:03o}",
                                           platform="darwin-arm64", archive=self.archive, archive_dir=None,
                                           integrations=self.integration)
                finally:
                    os.umask(original)
                self.assertIsNone(bundle.staged_tree_error(staged, digest, self.manifest_digest))
                for name in bundle.STAGING_FILES:
                    self.assertEqual((staged / name).stat().st_mode & 0o7777, 0o644, name)

    def test_a_pinned_archive_whose_manifest_the_lock_does_not_anchor_is_not_staged(self):
        data = json.loads(self.lock.read_text(encoding="utf-8"))
        data["vellum"]["sdk"]["darwin-arm64"]["manifest_digest"] = "0" * 64
        self.lock.write_text(json.dumps(data), encoding="utf-8")
        prefix = self.root / "prefix"
        with self.assertRaisesRegex(ValueError, "not pulp.lock's vellum.sdk_manifest_digest"):
            bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                          archive=self.archive, archive_dir=None, integrations=self.integration)
        self.assertFalse((bundle.staged_sdk_root(prefix, "v0.2.0") / "pulp-sdk-digest.txt").exists())

    def test_a_lock_without_the_manifest_anchor_is_refused(self):
        data = json.loads(self.lock.read_text(encoding="utf-8"))
        del data["vellum"]["sdk"]["darwin-arm64"]["manifest_digest"]
        self.lock.write_text(json.dumps(data), encoding="utf-8")
        with self.assertRaisesRegex(Exception, "no valid vellum.sdk_manifest_digest"):
            bundle.bundle(lock_path=self.lock, prefix=self.root / "prefix", platform="darwin-arm64",
                          archive=self.archive, archive_dir=None, integrations=self.integration)

    def test_staging_records_a_manifest_of_the_whole_archive(self):
        prefix = self.root / "prefix"
        staged = bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                               archive=self.archive, archive_dir=None, integrations=self.integration)
        digest = json.loads(self.lock.read_text(encoding="utf-8"))["vellum"]["sdk"]["darwin-arm64"]["digest"]
        lines = (staged / bundle.MANIFEST_NAME).read_text(encoding="utf-8").splitlines()
        self.assertEqual(lines[0], f"{bundle.MANIFEST_SCHEMA}\t{digest}")
        entries = {line.split("\t")[2]: line.split("\t")[:2] for line in lines[1:]}
        self.assertEqual(entries["sdk/lib/libvellum-gpu.dylib"],
                         ["file", hashlib.sha256(b"gpu").hexdigest()])
        self.assertIn("sdk/share/doc/Vellum/NOTICE.md", entries)
        # The CLI and tooling beside sdk/ are recorded too.
        self.assertIn("vellum_cli.py", entries)
        self.assertIn("node/bin/node", entries)
        # Every file of the archive, and not the marker or the manifest.
        on_disk = sorted(p.relative_to(staged).as_posix() for p in staged.rglob("*")
                         if p.is_file() and p.name not in ("pulp-sdk-digest.txt",
                                                           bundle.MANIFEST_NAME))
        self.assertEqual(sorted(entries), on_disk)
        # The manifest is published before the digest marker that means "staged".
        self.assertTrue((staged / "pulp-sdk-digest.txt").is_file())

    def test_manifest_records_the_owner_execute_bit_and_the_anchor_depends_on_it(self):
        # The CLI in the stand-in archive is not executable, the node binary is.
        def staged_manifest(executable_cli: bool) -> tuple[str, str]:
            source = self.root / ("exec" if executable_cli else "plain")
            (source / "node").mkdir(parents=True)
            (source / "node" / "node").write_bytes(b"node")
            (source / "node" / "node").chmod(0o755)
            (source / "cli.py").write_text("print('vellum')\n", encoding="utf-8")
            (source / "cli.py").chmod(0o755 if executable_cli else 0o644)
            (source / "sdk" / "share" / "doc" / "Vellum").mkdir(parents=True)
            (source / "sdk" / "share" / "doc" / "Vellum" / "NOTICE.md").write_text("n\n", encoding="utf-8")
            archive = self.root / f"{source.name}.tar.gz"
            with tarfile.open(archive, "w:gz") as tar:
                for name in ("sdk", "cli.py", "node"):
                    tar.add(source / name, arcname=name)
            digest = hashlib.sha256(archive.read_bytes()).hexdigest()
            anchor = bundle.archive_manifest_digest(archive, digest)
            with tempfile.TemporaryDirectory() as raw:
                tree = Path(raw) / "t"
                tree.mkdir()
                bundle._safe_extract(archive, tree)
                text = bundle.manifest_bytes(tree, digest).decode("utf-8")
            return text, anchor

        plain, plain_anchor = staged_manifest(False)
        executable, executable_anchor = staged_manifest(True)
        self.assertIn("exec\t", plain)
        self.assertRegex(plain, r"(?m)^exec\t[0-9a-f]{64}\tnode/node$")
        self.assertRegex(plain, r"(?m)^file\t[0-9a-f]{64}\tcli\.py$")
        self.assertRegex(executable, r"(?m)^exec\t[0-9a-f]{64}\tcli\.py$")
        self.assertTrue(plain.startswith("pulp.vellum-sdk-manifest.v3\t"))
        # The anchor covers the bit: the same bytes, one more x bit, another anchor.
        self.assertNotEqual(plain_anchor, executable_anchor)

    def test_manifest_records_a_symlink_as_a_link(self):
        sdk = self.root / "linked" / "sdk"
        (sdk / "lib").mkdir(parents=True)
        (sdk / "lib" / "libvellum-a.1.dylib").write_bytes(b"a")
        os.symlink("libvellum-a.1.dylib", sdk / "lib" / "libvellum-a.dylib")
        manifest = bundle.write_sdk_manifest(sdk.parent, "0" * 64)
        lines = manifest.read_text(encoding="utf-8").splitlines()
        self.assertIn("link\tlibvellum-a.1.dylib\tsdk/lib/libvellum-a.dylib", lines)

    def install_vellum(self, prefix: Path, **record) -> Path:
        """Stand in for `cmake --install` of a Vellum-mode tree, which carries its Vellum."""
        root = prefix / "share/pulp/vellum-sdk/0.2.0"
        root.mkdir(parents=True)
        # The install copies the whole pinned archive.
        with tarfile.open(self.archive, "r:gz") as tar:
            tar.extractall(root)
        # Match CMake's explicit directory permissions even in a private test home.
        for here, _, _ in os.walk(root):
            os.chmod(here, 0o755)
        digest = json.loads(self.lock.read_text(encoding="utf-8"))["vellum"]["sdk"]["darwin-arm64"]["digest"]
        values = {"schema": "pulp.vellum-sdk-provenance.v1", "version": "0.2.0",
                  "source": "pinned-release", "tag": "v0.2.0", "archive_sha256": digest,
                  "manifest_sha256": self.manifest_digest, "verified": True}
        values.update(record)
        (root / "pulp-vellum-provenance.json").write_text(json.dumps(values), encoding="utf-8")
        return root

    def test_an_installed_pinned_vellum_is_kept_and_completed(self):
        prefix = self.root / "prefix"
        root = self.install_vellum(prefix)
        staged = bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                               archive=self.archive, archive_dir=None,
                               integrations=self.integration)
        self.assertEqual(staged, root)
        # The installed tree is untouched; only the integrations and NOTICE are added.
        self.assertEqual((root / "sdk/lib/libvellum-gpu.dylib").read_bytes(), b"gpu")
        self.assertTrue((prefix / "share/pulp/integrations/pulp-vellum/bridge.hpp").is_file())
        self.assertIn("## Vellum SDK", (prefix / "NOTICE.md").read_text(encoding="utf-8"))

    def test_an_installed_pinned_record_over_changed_files_is_refused(self):
        # The record carries every expected digest; the files under it do not match.
        prefix = self.root / "prefix-changed"
        root = self.install_vellum(prefix)
        (root / "sdk/lib/libvellum-gpu.dylib").write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "differs from pulp.lock's pinned archive"):
            bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                          archive=self.archive, archive_dir=None, integrations=self.integration)
        self.assertFalse((prefix / "share/pulp/integrations").exists())

    def test_an_installed_pinned_record_needs_the_pinned_archive(self):
        prefix = self.root / "prefix-noarchive"
        self.install_vellum(prefix)
        with self.assertRaisesRegex(FileNotFoundError, "vellum.sdk_digest"):
            bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                          archive=None, archive_dir=self.root / "missing", integrations=self.integration)

    def test_an_archive_without_vellums_notice_has_no_manifest_anchor(self):
        bare = self.root / "bare.tar.gz"
        source = self.root / "bare-src" / "sdk" / "lib"
        source.mkdir(parents=True)
        (source / "libvellum.dylib").write_bytes(b"lib")
        with tarfile.open(bare, "w:gz") as tar:
            tar.add(source.parent, arcname="sdk")
        digest = hashlib.sha256(bare.read_bytes()).hexdigest()
        with self.assertRaisesRegex(ValueError, "no sdk/share/doc/Vellum/NOTICE.md"):
            bundle.archive_manifest_digest(bare, digest)

    def test_a_cached_staging_whose_files_changed_under_its_manifest_is_refused(self):
        # The manifest is still the anchored one; a staged file is not what it lists.
        prefix_root = self.root / "share-vellum"
        cache = self.root / "cache"
        cache.mkdir()
        shutil.copy(self.archive, cache / "vellum-sdk.tar.gz")  # the lock sdk_url names it so
        args = dict(selection="pinned", lock_path=self.lock, cache_dir=cache, prefix_root=prefix_root,
                    prefix=None, platform="darwin-arm64", integrations=self.integration)
        first = bundle.select(**args)
        self.assertEqual(first["source"], "fetched")
        self.assertEqual(bundle.select(**args)["source"], "cache")  # control
        config = prefix_root / "v0.2.0/share/pulp/vellum-sdk/0.2.0/sdk/lib/libvellum-gpu.dylib"
        config.write_bytes(b"changed")
        with self.assertRaisesRegex(bundle.vellum_release.Refusal, "differ from the anchored staging manifest"):
            bundle.select(**args)

    def test_a_cached_staging_loses_interpreter_bytecode_and_nothing_else(self):
        prefix_root = self.root / "share-vellum"
        cache = self.root / "cache"
        cache.mkdir()
        shutil.copy(self.archive, cache / "vellum-sdk.tar.gz")
        args = dict(selection="pinned", lock_path=self.lock, cache_dir=cache, prefix_root=prefix_root,
                    prefix=None, platform="darwin-arm64", integrations=self.integration)
        bundle.select(**args)
        staged = prefix_root / "v0.2.0/share/pulp/vellum-sdk/0.2.0"
        refused = "differ from the anchored staging manifest"

        # Python run on a staged script without -B leaves this behind.
        cached = staged / "__pycache__"
        cached.mkdir()
        pyc = cached / "vellum_cli.cpython-314.pyc"
        pyc.write_bytes(b"\x00bytecode")
        self.assertEqual(bundle.select(**args)["source"], "cache")
        self.assertFalse(pyc.exists(), "the bytecode is removed, not tolerated")
        self.assertFalse(cached.exists())

        for path, data, label in (
            (staged / "__pycache__" / "extra.py", b"print(1)\n", "non-bytecode file inside __pycache__"),
            (staged / "stray.pyc", b"\x00", ".pyc outside __pycache__"),
            (staged / "stray.txt", b"x", "other extra file"),
        ):
            path.parent.mkdir(exist_ok=True)
            path.write_bytes(data)
            with self.subTest(label), self.assertRaisesRegex(bundle.vellum_release.Refusal, refused):
                bundle.select(**args)
            path.unlink()
            if path.parent.name == "__pycache__":
                path.parent.rmdir()
        self.assertEqual(bundle.select(**args)["source"], "cache")  # control: strays gone

        # Bytecode beside a refused file does not rescue the staging.
        cached.mkdir()
        (cached / "vellum_cli.cpython-314.pyc").write_bytes(b"\x00")
        script = staged / "vellum_cli.py"
        original = script.read_bytes()
        script.write_bytes(original + b"# changed\n")
        with self.assertRaisesRegex(bundle.vellum_release.Refusal, refused):
            bundle.select(**args)
        script.write_bytes(original)

    def make_archive(self, name: str, members: dict[str, bytes]) -> tuple[Path, str]:
        archive = self.root / name
        with tarfile.open(archive, "w:gz") as tar:
            for member, data in members.items():
                info = tarfile.TarInfo(member)
                info.size, info.mode = len(data), 0o644
                tar.addfile(info, io.BytesIO(data))
        return archive, hashlib.sha256(archive.read_bytes()).hexdigest()

    def test_an_archive_shipping_a_reserved_staging_name_is_refused(self):
        # Staging writes these itself; an archive entry there would be overwritten
        # on publish and excluded on reuse, so the anchor would not describe it.
        for reserved in ("pulp-sdk-manifest.txt", "pulp-sdk-digest.txt", "pulp-vellum-provenance.json"):
            with self.subTest(reserved=reserved):
                archive, digest = self.make_archive(f"reserved-{reserved}.tar.gz", {
                    "sdk/share/doc/Vellum/NOTICE.md": b"notice\n", reserved: b"planted\n"})
                with self.assertRaisesRegex(ValueError, "a name staging reserves"):
                    bundle.archive_manifest_digest(archive, digest)

    def test_staging_refuses_an_archive_shipping_a_reserved_name(self):
        archive, digest = self.make_archive("reserved-publish.tar.gz", {
            "sdk/share/doc/Vellum/NOTICE.md": b"notice\n", "pulp-sdk-manifest.txt": b"planted\n"})
        self.lock.write_text(json.dumps({"schema": "pulp.lock.v2", "vellum": {"tag": "v0.2.0",
            "sdk": {"darwin-arm64": {"digest": digest,
                                                    "manifest_digest": "0" * 64,
                                                    "url": "https://example.invalid/vellum-sdk.tar.gz"}}}}),
                             encoding="utf-8")
        prefix = self.root / "prefix-reserved"
        with self.assertRaisesRegex(ValueError, "a name staging reserves"):
            bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                          archive=archive, archive_dir=None, integrations=self.integration)
        self.assertFalse(bundle.staged_sdk_root(prefix, "v0.2.0").exists())

    def test_an_archive_whose_notice_is_not_utf8_has_no_anchor(self):
        archive, digest = self.make_archive("latin1.tar.gz", {"sdk/share/doc/Vellum/NOTICE.md": b"caf\xe9\n"})
        with self.assertRaisesRegex(ValueError, "is not UTF-8"):
            bundle.archive_manifest_digest(archive, digest)

    def test_an_installed_pinned_vellum_with_a_changed_mode_is_refused(self):
        prefix = self.root / "prefix-mode"
        root = self.install_vellum(prefix)
        os.chmod(root / "sdk/lib/libvellum-gpu.dylib", 0o4777)
        with self.assertRaisesRegex(ValueError, "libvellum-gpu.dylib differs"):
            bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                          archive=self.archive, archive_dir=None, integrations=self.integration)

    def test_an_installed_pinned_vellum_with_an_added_empty_directory_is_refused(self):
        prefix = self.root / "prefix-emptydir"
        root = self.install_vellum(prefix)
        (root / "sdk/lib/extra").mkdir()
        with self.assertRaisesRegex(ValueError, "sdk/lib/extra differs"):
            bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                          archive=self.archive, archive_dir=None, integrations=self.integration)

    def test_an_installed_pinned_vellum_with_a_symlinked_record_is_refused(self):
        prefix = self.root / "prefix-linkrecord"
        root = self.install_vellum(prefix)
        record = root / "pulp-vellum-provenance.json"
        outside = self.root / "outside.json"
        outside.write_bytes(record.read_bytes())
        record.unlink()
        os.symlink(outside, record)
        with self.assertRaisesRegex(ValueError, "is a symlink"):
            bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                          archive=self.archive, archive_dir=None, integrations=self.integration)

    def test_a_refused_staging_recovers_by_removing_the_named_directory(self):
        prefix_root = self.root / "share-vellum-retry"
        cache = self.root / "cache-retry"
        cache.mkdir()
        shutil.copy(self.archive, cache / "vellum-sdk.tar.gz")
        args = dict(selection="pinned", lock_path=self.lock, cache_dir=cache, prefix_root=prefix_root,
                    prefix=None, platform="darwin-arm64", integrations=self.integration)
        bundle.select(**args)
        (prefix_root / "v0.2.0/share/pulp/vellum-sdk/0.2.0/sdk/lib/libvellum-gpu.dylib").write_bytes(b"changed")
        with self.assertRaises(bundle.vellum_release.Refusal) as caught:
            bundle.select(**args)
        named = str(caught.exception).split("remove ", 1)[1].split(" (", 1)[0]
        self.assertEqual(Path(named), prefix_root / "v0.2.0")
        shutil.rmtree(named)  # what the message tells the user to do
        self.assertEqual(bundle.select(**args)["source"], "fetched")

    def stage_pinned(self, name: str) -> tuple[dict, Path]:
        prefix_root = self.root / f"share-{name}"
        cache = self.root / f"cache-{name}"
        cache.mkdir()
        shutil.copy(self.archive, cache / "vellum-sdk.tar.gz")
        args = dict(selection="pinned", lock_path=self.lock, cache_dir=cache, prefix_root=prefix_root,
                    prefix=None, platform="darwin-arm64", integrations=self.integration)
        bundle.select(**args)
        self.assertEqual(bundle.select(**args)["source"], "cache")  # control: reuse works untouched
        return args, prefix_root / "v0.2.0/share/pulp/vellum-sdk/0.2.0"

    def test_reuse_refuses_an_entry_others_can_write(self):
        for target, mode in (("sdk/lib", 0o777), ("sdk/lib/libvellum-gpu.dylib", 0o666),
                             ("vellum_cli.py", 0o4755)):
            with self.subTest(target=target):
                args, staged = self.stage_pinned(f"mode-{len(list(self.root.iterdir()))}")
                os.chmod(staged / target, mode)
                with self.assertRaisesRegex(bundle.vellum_release.Refusal, "has mode"):
                    bundle.select(**args)

    def test_reuse_accepts_the_modes_windows_reports(self):
        # Windows shows every writable file as 0666 and every directory as 0777.
        args, staged = self.stage_pinned("windows-modes")
        os.chmod(staged / "sdk/lib", 0o777)
        os.chmod(staged / "sdk/lib/libvellum-gpu.dylib", 0o666)
        with unittest.mock.patch.object(bundle, "HAS_POSIX_MODES", False):
            self.assertEqual(bundle.select(**args)["source"], "cache")
            (staged / "sdk/lib/libvellum-gpu.dylib").write_bytes(b"changed")
            with self.assertRaisesRegex(bundle.vellum_release.Refusal, "differ from the anchored"):
                bundle.select(**args)

    def test_reuse_refuses_an_extra_file_without_the_mode_check(self):
        args, staged = self.stage_pinned("windows-extra")
        (staged / "sdk/lib/extra.dll").write_bytes(b"extra")
        with unittest.mock.patch.object(bundle, "HAS_POSIX_MODES", False):
            with self.assertRaisesRegex(bundle.vellum_release.Refusal, "differ from the anchored"):
                bundle.select(**args)

    def test_the_sdk_directory_configure_reads_has_forward_slashes(self):
        args, _staged = self.stage_pinned("posix")
        windows = PureWindowsPath("C:\\Users\\A Dev\\.local\\share\\pulp\\vellum")
        with unittest.mock.patch.object(bundle, "staged_sdk_root", return_value=windows), \
                unittest.mock.patch.object(bundle, "staged_digest",
                                           return_value=bundle.locked_sdk(self.lock, "darwin-arm64")[1]["digest"]), \
                unittest.mock.patch.object(bundle, "staged_tree_error", return_value=None):
            self.assertEqual(bundle.select(**args)["sdk_dir"],
                             "C:/Users/A Dev/.local/share/pulp/vellum/sdk")

    def test_reuse_refuses_a_fifo_without_opening_it(self):
        args, staged = self.stage_pinned("fifo")
        os.mkfifo(staged / "sdk/lib/pipe")
        with self.assertRaisesRegex(bundle.vellum_release.Refusal, "not a file, directory or link"):
            bundle.select(**args)  # opening the FIFO would block here

    def test_reuse_turns_an_unrecordable_name_into_a_refusal(self):
        args, staged = self.stage_pinned("name")
        (staged / "sdk/lib/a;b").write_bytes(b"x")
        with self.assertRaisesRegex(bundle.vellum_release.Refusal, "cannot be recorded"):
            bundle.select(**args)

    def test_normalised_modes_pass_the_reuse_check(self):
        # What 3.11's extraction leaves (the archive's own modes) is normalised the way 3.12 extracts.
        tree = self.root / "loose-modes"
        (tree / "sub").mkdir(parents=True)
        (tree / "sub" / "f").write_bytes(b"x")
        os.chmod(tree / "sub" / "f", 0o6777)
        os.chmod(tree / "sub", 0o1777)
        self.assertIsNotNone(bundle.unsafe_entry(tree))  # control
        bundle.normalise_modes(tree)
        self.assertIsNone(bundle.unsafe_entry(tree))
        self.assertEqual(os.stat(tree / "sub" / "f").st_mode & 0o7777, 0o755)

    def test_extraction_drops_write_and_special_bits_on_every_interpreter(self):
        archive, digest = self.make_archive("modes.tar.gz", {"sdk/share/doc/Vellum/NOTICE.md": b"n\n"})
        loose = self.root / "loose.tar.gz"
        with tarfile.open(archive) as source, tarfile.open(loose, "w:gz") as tar:
            for member in source.getmembers():
                member.mode = 0o6777
                tar.addfile(member, source.extractfile(member))
        out = self.root / "loose-out"
        out.mkdir()
        bundle._safe_extract(loose, out)
        self.assertEqual(bundle.unsafe_entry(out), None)

    def test_names_the_cmake_reader_cannot_carry_are_refused(self):
        for bad in ("a\\b", "a[b", "a]b", "a\rb", "a;b"):
            with self.subTest(name=bad), self.assertRaisesRegex(ValueError, "cannot be recorded"):
                bundle._recordable(bad)
        self.assertEqual(bundle._recordable("fonts/NotoSansJP[wght].ttf"), "fonts/NotoSansJP[wght].ttf")

    def test_reserved_names_and_case_collisions_are_refused_in_any_case(self):
        for members in ({"PULP-SDK-DIGEST.TXT": b"x"},
                        {"sdk/lib/Core.h": b"a", "sdk/lib/core.h": b"b"}):
            with self.subTest(members=sorted(members)):
                tree = self.root / f"case-{len(list(self.root.iterdir()))}"
                for name, data in {"sdk/share/doc/Vellum/NOTICE.md": b"n\n", **members}.items():
                    (tree / name).parent.mkdir(parents=True, exist_ok=True)
                    (tree / name).write_bytes(data)
                listed = {p.relative_to(tree).as_posix() for p in tree.rglob("*") if p.is_file()}
                if not set(members) <= listed:
                    self.skipTest("this volume folds case, so a collision cannot be built here")
                self.assertIsNotNone(bundle.staging_layout_error(tree))

    def test_an_installed_unverified_vellum_is_refused(self):
        for record in ({"source": "local", "verified": False},
                       {"verified": False},
                       {"archive_sha256": "0" * 64},
                       {"manifest_sha256": "0" * 64}):
            prefix = self.root / f"prefix-{len(list(self.root.iterdir()))}"
            self.install_vellum(prefix, **record)
            with self.assertRaisesRegex(ValueError, "not pulp.lock's verified pinned release"):
                bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                              archive=self.archive, archive_dir=None,
                              integrations=self.integration)

    def test_changed_archive_fails_closed(self):
        self.archive.write_bytes(self.archive.read_bytes() + b"changed")
        with self.assertRaisesRegex(ValueError, "vellum.sdk_digest"):
            bundle.bundle(lock_path=self.lock, prefix=self.root / "prefix", platform="darwin-arm64",
                          archive=self.archive, archive_dir=None, integrations=self.integration)

    def test_missing_archive_names_lock_digest(self):
        digest = json.loads(self.lock.read_text(encoding="utf-8"))["vellum"]["sdk"]["darwin-arm64"]["digest"]
        with self.assertRaisesRegex(FileNotFoundError, "vellum.sdk_digest"):
            bundle.bundle(lock_path=self.lock, prefix=self.root / "prefix", platform="darwin-arm64",
                          archive=None, archive_dir=self.root / "missing", integrations=self.integration)
        self.assertTrue(digest)

    def test_unsupported_platform_is_refused_before_archive_lookup(self):
        with self.assertRaisesRegex(ValueError, "no Vellum SDK for linux-x64"):
            bundle.bundle(lock_path=self.lock, prefix=self.root / "prefix", platform="linux-x64",
                          archive=self.archive, archive_dir=None, integrations=self.integration)

    def test_tar_member_cannot_escape_destination(self):
        archive = self.root / "escape.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            info = tarfile.TarInfo("../outside")
            info.size = 1
            tar.addfile(info, __import__("io").BytesIO(b"x"))
        with self.assertRaisesRegex(ValueError, "escapes destination"):
            bundle._safe_extract(archive, self.root / "destination")

    def test_symlink_member_cannot_escape_destination(self):
        archive = self.root / "link.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            info = tarfile.TarInfo("sdk/link")
            info.type = tarfile.SYMTYPE
            info.linkname = "../../outside"
            tar.addfile(info)
        with self.assertRaisesRegex(ValueError, "link escapes destination|not canonical"):
            bundle._safe_extract(archive, self.root / "destination")

    def test_symlink_target_with_parent_segment_is_refused_even_inside(self):
        archive = self.root / "inside-link.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            info = tarfile.TarInfo("sdk/a/link")
            info.type = tarfile.SYMTYPE
            info.linkname = "../b"
            tar.addfile(info)
        with self.assertRaisesRegex(ValueError, "symlink target is not canonical"):
            bundle._safe_extract(archive, self.root / "destination")

    def test_staging_extracts_the_bytes_it_hashed(self):
        seen = []
        real = bundle._safe_extract

        def record(archive, destination):
            seen.append((archive, archive.read_bytes()))
            return real(archive, destination)

        digest = hashlib.sha256(self.archive.read_bytes()).hexdigest()
        with unittest.mock.patch.object(bundle, "_safe_extract", record):
            bundle._publish(self.archive, digest, "v0.2.0", self.root / "prefix", self.integration,
                            "darwin-arm64")
        self.assertEqual(len(seen), 1)
        self.assertNotEqual(seen[0][0], self.archive)
        self.assertEqual(seen[0][1], self.archive.read_bytes())

    def test_archive_changed_after_its_check_is_refused(self):
        digest = hashlib.sha256(self.archive.read_bytes()).hexdigest()
        self.archive.write_bytes(self.archive.read_bytes() + b"swapped")
        with self.assertRaisesRegex(ValueError, "changed"):
            bundle._publish(self.archive, digest, "v0.2.0", self.root / "prefix", self.integration,
                            "darwin-arm64")
        self.assertFalse((self.root / "prefix" / "share" / "pulp" / "vellum-sdk").exists())

    def test_hardlink_name_is_resolved_from_extraction_root(self):
        archive = self.root / "hardlink.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            info = tarfile.TarInfo("sdk/link")
            info.type = tarfile.LNKTYPE
            info.linkname = "../outside"
            tar.addfile(info)
        with self.assertRaisesRegex(ValueError, "link escapes destination"):
            bundle._safe_extract(archive, self.root / "destination")

    def test_member_written_through_symlink_is_refused(self):
        archive = self.root / "symlink-follow.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            link = tarfile.TarInfo("sdk/link")
            link.type = tarfile.SYMTYPE
            link.linkname = "real"
            tar.addfile(link)
            data = tarfile.TarInfo("sdk/link/file")
            data.size = 1
            tar.addfile(data, io.BytesIO(b"x"))
        with self.assertRaisesRegex(ValueError, "follows symlink"):
            bundle._safe_extract(archive, self.root / "destination")

    def test_special_member_is_refused_on_every_python(self):
        archive = self.root / "fifo.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            info = tarfile.TarInfo("sdk/pipe")
            info.type = tarfile.FIFOTYPE
            tar.addfile(info)
        with self.assertRaisesRegex(ValueError, "not a regular file"):
            bundle._safe_extract(archive, self.root / "destination")

    def test_hardlink_to_symlink_member_is_refused(self):
        archive = self.root / "hardlink-symlink.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            link = tarfile.TarInfo("sdk/link")
            link.type = tarfile.SYMTYPE
            link.linkname = "real"
            tar.addfile(link)
            hard = tarfile.TarInfo("sdk/hard")
            hard.type = tarfile.LNKTYPE
            hard.linkname = "sdk/link"
            tar.addfile(hard)
        with self.assertRaisesRegex(ValueError, "hardlink targets a symlink"):
            bundle._safe_extract(archive, self.root / "destination")

    def test_setuid_and_world_write_bits_are_stripped(self):
        archive = self.root / "setuid.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            info = tarfile.TarInfo("sdk/tool")
            info.size = 1
            info.mode = 0o6777
            tar.addfile(info, io.BytesIO(b"x"))
        destination = self.root / "destination"
        bundle._safe_extract(archive, destination)
        mode = (destination / "sdk" / "tool").stat().st_mode & 0o7777
        self.assertEqual(mode & 0o7022, 0, oct(mode))

    def test_parent_segment_cannot_bypass_symlink_check(self):
        archive = self.root / "dotdot.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            link = tarfile.TarInfo("sdk/link")
            link.type = tarfile.SYMTYPE
            link.linkname = "real"
            tar.addfile(link)
            directory = tarfile.TarInfo("sdk/x")
            directory.type = tarfile.DIRTYPE
            tar.addfile(directory)
            data = tarfile.TarInfo("sdk/x/../link/file")
            data.size = 1
            tar.addfile(data, io.BytesIO(b"x"))
        with self.assertRaisesRegex(ValueError, "not canonical"):
            bundle._safe_extract(archive, self.root / "destination")

    def test_dot_segment_cannot_bypass_symlink_check(self):
        archive = self.root / "dot.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            link = tarfile.TarInfo("./sdk/link")
            link.type = tarfile.SYMTYPE
            link.linkname = "real"
            tar.addfile(link)
            data = tarfile.TarInfo("sdk/./link/file")
            data.size = 1
            tar.addfile(data, io.BytesIO(b"x"))
        with self.assertRaisesRegex(ValueError, "follows symlink"):
            bundle._safe_extract(archive, self.root / "destination")

    def test_hardlink_parent_segment_is_refused(self):
        archive = self.root / "hardlink-dotdot.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            link = tarfile.TarInfo("sdk/link")
            link.type = tarfile.SYMTYPE
            link.linkname = "real"
            tar.addfile(link)
            hard = tarfile.TarInfo("sdk/hard")
            hard.type = tarfile.LNKTYPE
            hard.linkname = "sdk/x/../link"
            tar.addfile(hard)
        with self.assertRaisesRegex(ValueError, "not canonical"):
            bundle._safe_extract(archive, self.root / "destination")

    def test_failed_staging_leaves_no_partial_sdk(self):
        prefix = self.root / "prefix"
        original = bundle._merge_notice

        def fail(*args, **kwargs):
            raise ValueError("synthetic notice failure")

        bundle._merge_notice = fail
        try:
            with self.assertRaisesRegex(ValueError, "synthetic notice failure"):
                bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                              archive=self.archive, archive_dir=None, integrations=self.integration)
        finally:
            bundle._merge_notice = original
        self.assertFalse((prefix / "share/pulp/vellum-sdk/0.2.0").exists())
        # A rerun must be able to stage the SDK after the failed attempt.
        self.assertTrue(bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                                      archive=self.archive, archive_dir=None, integrations=self.integration).is_dir())

    def test_interrupted_publication_is_not_marked_staged_and_recovers(self):
        prefix = self.root / "prefix"
        original = bundle._publish_step

        def interrupt():
            raise OSError("synthetic interruption between renames")

        bundle._publish_step = interrupt
        try:
            with self.assertRaisesRegex(OSError, "synthetic interruption"):
                bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                              archive=self.archive, archive_dir=None, integrations=self.integration)
        finally:
            bundle._publish_step = original
        sdk_root = prefix / "share/pulp/vellum-sdk/0.2.0"
        # setup.sh skips staging only when this marker exists.
        self.assertFalse((sdk_root / "pulp-sdk-digest.txt").exists())
        self.assertTrue((prefix / "share/pulp" / bundle.PUBLISH_PENDING).exists())
        staged = bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                               archive=self.archive, archive_dir=None, integrations=self.integration)
        self.assertTrue((staged / "pulp-sdk-digest.txt").is_file())
        self.assertTrue((prefix / "share/pulp/integrations/pulp-vellum/bridge.hpp").is_file())
        self.assertFalse((prefix / "share/pulp" / bundle.PUBLISH_PENDING).exists())

    def test_foreign_integrations_without_pending_marker_are_not_replaced(self):
        prefix = self.root / "prefix"
        foreign = prefix / "share/pulp/integrations"
        foreign.mkdir(parents=True)
        with self.assertRaisesRegex(FileExistsError, "refusing to overwrite staged integrations"):
            bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                          archive=self.archive, archive_dir=None, integrations=self.integration)
        self.assertTrue(foreign.is_dir())

    def test_existing_staged_sdk_is_not_overwritten(self):
        prefix = self.root / "prefix"
        bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                      archive=self.archive, archive_dir=None, integrations=self.integration)
        with self.assertRaisesRegex(FileExistsError, "refusing to overwrite staged Vellum SDK"):
            bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                          archive=self.archive, archive_dir=None, integrations=self.integration)

    def test_a_staging_without_a_manifest_is_staged_again(self):
        prefix = self.root / "prefix"
        staged = bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                               archive=self.archive, archive_dir=None, integrations=self.integration)
        # What a host staged before the manifest existed: the digest marker,
        # the SDK and the integrations, but no manifest.
        (staged / bundle.MANIFEST_NAME).unlink()
        (staged / "sdk" / "stale.txt").write_text("from the old staging\n", encoding="utf-8")
        tag, digest, _ = bundle._lock(self.lock, "darwin-arm64")
        self.assertIsNone(bundle.staged_digest(prefix, tag))
        restaged = bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                                 archive=self.archive, archive_dir=None, integrations=self.integration)
        self.assertTrue((restaged / bundle.MANIFEST_NAME).is_file())
        self.assertFalse((restaged / "sdk" / "stale.txt").exists())
        self.assertEqual(bundle.staged_digest(prefix, tag), digest)
        self.assertEqual((prefix / "NOTICE.md").read_text(encoding="utf-8").count("## Vellum SDK"), 1)

    def test_a_staging_with_an_sdk_only_manifest_is_staged_again(self):
        prefix = self.root / "prefix"
        staged = bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                               archive=self.archive, archive_dir=None, integrations=self.integration)
        # An older staging's manifest covered only sdk/ (schema v1).
        manifest = staged / bundle.MANIFEST_NAME
        tag, digest, _ = bundle._lock(self.lock, "darwin-arm64")
        manifest.write_text(f"pulp.vellum-sdk-manifest.v1\t{digest}\n", encoding="utf-8")
        self.assertIsNone(bundle.staged_digest(prefix, tag))
        restaged = bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                                 archive=self.archive, archive_dir=None, integrations=self.integration)
        self.assertTrue(bundle.current_manifest(restaged))
        self.assertEqual(bundle.staged_digest(prefix, tag), digest)

    def test_a_manifest_for_another_archive_is_staged_again(self):
        prefix = self.root / "prefix"
        staged = bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                               archive=self.archive, archive_dir=None, integrations=self.integration)
        tag, digest, _ = bundle._lock(self.lock, "darwin-arm64")
        self.assertTrue(bundle.current_manifest(staged))  # control: the fresh staging is current
        manifest = staged / bundle.MANIFEST_NAME
        lines = manifest.read_text(encoding="utf-8").splitlines(keepends=True)
        lines[0] = f"{bundle.MANIFEST_SCHEMA}\t{'0' * 64}\n"
        manifest.write_text("".join(lines), encoding="utf-8")
        self.assertFalse(bundle.current_manifest(staged))
        self.assertIsNone(bundle.staged_digest(prefix, tag))
        restaged = bundle.bundle(lock_path=self.lock, prefix=prefix, platform="darwin-arm64",
                                 archive=self.archive, archive_dir=None, integrations=self.integration)
        self.assertEqual((restaged / bundle.MANIFEST_NAME).read_text(encoding="utf-8").splitlines()[0],
                         f"{bundle.MANIFEST_SCHEMA}\t{digest}")
        self.assertEqual(bundle.staged_digest(prefix, tag), digest)

    def test_notice_merge_is_idempotent(self):
        prefix = self.root / "prefix"
        prefix.mkdir()
        staged = self.root / "staged"
        (staged / "sdk/share/doc/Vellum").mkdir(parents=True)
        (staged / "sdk/share/doc/Vellum/NOTICE.md").write_text("Vellum notice\n", encoding="utf-8")
        bundle._merge_notice(prefix, staged)
        first = (prefix / "NOTICE.md").read_text(encoding="utf-8")
        bundle._merge_notice(prefix, staged)
        self.assertEqual(first, (prefix / "NOTICE.md").read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
