#!/usr/bin/env python3
"""Tests for script_inputs_store.py: the fragment layout of the script-test input list.

The point of the layout is that two independent pull requests that each add
a script test merge without a conflict. `MergeTests` proves that with a real
git three-way merge, and runs the identical scenario against the single-file
layout as its negative control: that one must conflict, or the merge test is
not measuring anything.
"""
from __future__ import annotations

import errno
import json
import os
import stat
import subprocess
import sys
import tempfile
import unittest
from functools import partial
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import script_inputs_store as store  # noqa: E402

GIT_ENV = {"PATH": "/usr/bin:/bin:/opt/homebrew/bin:/usr/local/bin", "HOME": "/nonexistent",
           "GIT_CONFIG_NOSYSTEM": "1", "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@t",
           "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@t",
           # git commit may start "git maintenance run --auto" in the background; its
           # repack then writes into .git while the temporary directory is removed.
           "GIT_CONFIG_COUNT": "2",
           "GIT_CONFIG_KEY_0": "maintenance.auto", "GIT_CONFIG_VALUE_0": "false",
           "GIT_CONFIG_KEY_1": "gc.auto", "GIT_CONFIG_VALUE_1": "0"}


def entry(name: str) -> dict:
    return {"entry": f"tools/scripts/test_{name}.py", "inputs": [f"tools/scripts/test_{name}.py"],
            "kind": "python"}


def sample_doc() -> dict:
    return {
        "schema": "pulp-ctest-script-inputs/v1",
        "executables_scanned_for": ["data", "spawns"],
        "executable_targets": {"Pulp UI Script Fixture": "PulpUiScriptFixture_Standalone"},
        "executables": {"pulp-test-a": {"data": "none", "inputs": [], "kind": "compiled", "sources": [],
                                        "undeclared_sources": []}},
        "executables_scanned": ["Pulp UI Script Fixture", "pulp-test-a", "pulp-test-b"],
        "tests": {name: entry(name) for name in ("alpha", "bravo", "charlie", "delta")},
    }


class Repo:
    def __init__(self, root: Path) -> None:
        self.root = root
        self.git("init", "-q", "-b", "main")

    def git(self, *args: str, check: bool = True) -> subprocess.CompletedProcess:
        return subprocess.run(["git", "-C", str(self.root), *args], env=GIT_ENV, capture_output=True,
                              text=True, encoding="utf-8", check=check)

    def commit(self, msg: str) -> None:
        self.git("add", "--", "test")
        self.git("commit", "-q", "-m", msg)



class FixtureGitEnvironmentTests(unittest.TestCase):
    def test_maintenance_is_disabled_in_fixture_repositories(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Repo(Path(tmp))
            self.assertEqual(repo.git("config", "--get", "maintenance.auto").stdout.strip(), "false")
            self.assertEqual(repo.git("config", "--get", "gc.auto").stdout.strip(), "0")


class SlugTests(unittest.TestCase):
    def test_a_safe_lowercase_name_is_its_own_slug(self) -> None:
        self.assertEqual(store.slug("script-test-inputs-drift"), "script-test-inputs-drift")

    def test_other_names_are_hashed_and_cannot_collide_by_case(self) -> None:
        a, b = store.slug("Pulp UI A"), store.slug("pulp ui a")
        self.assertNotEqual(a.lower(), b.lower())
        self.assertRegex(a, r"^[a-z0-9._-]+--[0-9a-f]{10}$")
        # A safe name that looks like a hashed slug is hashed too, so it cannot shadow one.
        self.assertNotEqual(store.slug(a), a)

    def test_a_slug_depends_on_its_own_name_only(self) -> None:
        self.assertEqual(store.slug("Pulp UI A"), store.slug("Pulp UI A"))


class RoundTripTests(unittest.TestCase):
    def test_split_then_join_is_the_same_document(self) -> None:
        doc = sample_doc()
        self.assertEqual(store.join(store.split(doc)), doc)

    def test_a_document_without_compiled_entries_round_trips_without_them(self) -> None:
        doc = {"schema": "pulp-ctest-script-inputs/v1", "tests": {"alpha": entry("alpha")}}
        self.assertEqual(store.join(store.split(doc)), doc)

    def test_one_fragment_per_entry(self) -> None:
        files = store.split(sample_doc())
        self.assertIn("tests/alpha.json", files)
        self.assertIn("executables/pulp-test-b.json", files)
        self.assertEqual(sum(1 for f in files if f.startswith("tests/")), 4)
        self.assertEqual(sum(1 for f in files if f.startswith("executables/")), 3)

    def test_the_checked_in_list_round_trips(self) -> None:
        root = HERE.parents[1]
        if not (root / store.FRAGMENT_DIR).is_dir():
            self.skipTest("no fragment directory in this checkout")
        doc = store.load(root)
        self.assertGreater(len(doc["tests"]), 100)
        self.assertEqual(store.join(store.split(doc)), doc)
        self.assertEqual(store.split(doc), store._read_dir(root / store.FRAGMENT_DIR),
                         "every fragment is in canonical form: regenerate with script_test_inputs.py --write")


class ConsistencyTests(unittest.TestCase):
    def test_a_fragment_under_the_wrong_name_is_refused(self) -> None:
        files = store.split(sample_doc())
        files["tests/zulu.json"] = files.pop("tests/alpha.json")
        with self.assertRaisesRegex(store.StoreError, "holds 'alpha'"):
            store.join(files)

    def test_a_stray_file_is_refused(self) -> None:
        files = store.split(sample_doc())
        files["notes.txt"] = "hi\n"
        with self.assertRaisesRegex(store.StoreError, "unexpected file"):
            store.join(files)

    def test_conflict_markers_are_refused(self) -> None:
        files = store.split(sample_doc())
        files["tests/alpha.json"] = "<<<<<<< ours\n" + files["tests/alpha.json"] + ">>>>>>> theirs\n"
        with self.assertRaises(store.StoreError):
            store.join(files)

    def test_missing_meta_is_refused(self) -> None:
        files = store.split(sample_doc())
        del files[store.META_FILE]
        with self.assertRaisesRegex(store.StoreError, "meta.json"):
            store.join(files)


class WriteTests(unittest.TestCase):
    def test_write_touches_only_changed_fragments_and_removes_stale_ones(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp) / "list"
            doc = sample_doc()
            self.assertGreater(len(store.write_path(d, doc)), 5)
            self.assertEqual(store.write_path(d, doc), [])
            doc["tests"]["alpha"]["inputs"].append("tools/scripts/extra.py")
            del doc["tests"]["delta"]
            self.assertEqual(store.write_path(d, doc), ["tests/alpha.json", "tests/delta.json"])
            self.assertFalse((d / "tests/delta.json").exists())
            self.assertEqual(store.load_path(d), doc)


class WorkingTreeLitterTests(unittest.TestCase):
    def test_desktop_and_editor_litter_is_ignored_but_other_strays_are_not(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp) / "list"
            doc = sample_doc()
            store.write_path(d, doc)
            for rel in (".DS_Store", "tests/.DS_Store", "tests/.alpha.json.swp", "tests/alpha.json~",
                        "tests/alpha.json.orig", ".idea/workspace.xml"):
                (d / rel).parent.mkdir(parents=True, exist_ok=True)
                (d / rel).write_bytes(b"\x00\x01 not json")
            self.assertEqual(store.load_path(d), doc)
            self.assertEqual(store.write_path(d, doc), [], "a rewrite must not delete or report litter")
            self.assertTrue((d / ".DS_Store").exists())
            # Control: a stray file that is not litter is still refused.
            (d / "tests" / "notes.txt").write_text("hi\n", encoding="utf-8")
            with self.assertRaisesRegex(store.StoreError, "unexpected file"):
                store.load_path(d)


class RefTests(unittest.TestCase):
    def test_load_ref_reads_fragments_and_the_older_single_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Repo(Path(tmp))
            legacy = sample_doc()
            (repo.root / "test").mkdir()
            (repo.root / store.LEGACY_LIST).write_text(store.dumps(legacy), encoding="utf-8")
            repo.commit("single file")
            old = repo.git("rev-parse", "HEAD").stdout.strip()
            repo.git("rm", "-q", store.LEGACY_LIST.as_posix())
            new_doc = sample_doc()
            new_doc["tests"]["echo"] = entry("echo")
            store.write_path(repo.root / store.FRAGMENT_DIR, new_doc)
            repo.commit("fragments")
            self.assertEqual(store.load_ref(repo.root, old), legacy)
            self.assertEqual(store.load_ref(repo.root, "HEAD"), new_doc)
            self.assertEqual(store.load(repo.root), new_doc)
            self.assertIsNone(store.load_ref(repo.root, "no-such-ref"))
            ident_old = store.ref_identity(repo.root, old)
            ident_new = store.ref_identity(repo.root, "HEAD")
            self.assertTrue(ident_old and ident_new and ident_old != ident_new)

    def test_spool_failure_does_not_read_legacy_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Repo(Path(tmp))
            doc = sample_doc()
            store.write_path(repo.root / store.FRAGMENT_DIR, doc)
            store.write_path(repo.root / store.LEGACY_LIST, {"tests": {"old": entry("old")}})
            repo.commit("fragments and legacy file")
            self.assertEqual(store.load_ref(repo.root, "HEAD", env=GIT_ENV), doc)

            run = subprocess.run

            def list_fragments(command, **kwargs):
                self.assertEqual(command[3], "ls-tree")
                return run(command, **kwargs)

            with mock.patch.object(tempfile, "TemporaryFile", side_effect=OSError(errno.ENOSPC, "disk full")), \
                    mock.patch.object(subprocess, "run", side_effect=list_fragments) as git:
                with self.assertRaisesRegex(store.StoreError, "cannot spool git cat-file --batch request"):
                    store.load_ref(repo.root, "HEAD", env=GIT_ENV)
            git.assert_called_once()

    def test_strict_ref_read_rejects_a_missing_fragment_blob(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Repo(Path(tmp))
            store.write_path(repo.root / store.FRAGMENT_DIR, sample_doc())
            store.write_path(repo.root / store.LEGACY_LIST, {"tests": {}})
            repo.commit("fragments and legacy file")
            meta = store.FRAGMENT_DIR / store.META_FILE
            oid = repo.git("rev-parse", f"HEAD:{meta.as_posix()}").stdout.strip()
            (repo.root / ".git" / "objects" / oid[:2] / oid[2:]).unlink()
            with self.assertRaisesRegex(store.StoreError, "unreadable fragment"):
                store.load_ref(repo.root, "HEAD", strict=True)

    def test_strict_ref_read_rejects_incomplete_batch_frames(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Repo(Path(tmp))
            doc = sample_doc()
            store.write_path(repo.root / store.FRAGMENT_DIR, doc)
            repo.commit("Write fragments")
            real_git = store._git

            def alter_output(rewrite):
                def run(root, *args, **kwargs):
                    result = real_git(root, *args, **kwargs)
                    if args == ("cat-file", "--batch"):
                        result.stdout = rewrite(result.stdout)
                    return result
                return run

            def overstate_length(data):
                header, rest = data.split(b"\n", 1)
                oid, kind, length = header.split()
                return b" ".join((oid, kind, str(int(length) + len(data)).encode())) + b"\n" + rest

            self.assertEqual(store.load_ref(repo.root, "HEAD", strict=True), doc)
            for rewrite in (lambda data: data[:-1], lambda data: data + b"x", overstate_length):
                with self.subTest(rewrite=rewrite), mock.patch.object(
                    store, "_git", side_effect=alter_output(rewrite),
                ):
                    with self.assertRaises(store.StoreError):
                        store.load_ref(repo.root, "HEAD", strict=True)

    def test_strict_ref_read_rejects_a_tree_listing_without_its_final_nul(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Repo(Path(tmp))
            doc = sample_doc()
            store.write_path(repo.root / store.FRAGMENT_DIR, doc)
            repo.commit("Write fragments")
            self.assertEqual(store.load_ref(repo.root, "HEAD", strict=True), doc)
            real_git = store._git

            def truncate_listing(root, *args, **kwargs):
                result = real_git(root, *args, **kwargs)
                if args[0] == "ls-tree" and "-z" in args:
                    self.assertTrue(result.stdout.endswith(b"\0"))
                    result.stdout = result.stdout[:-1]
                return result

            with mock.patch.object(store, "_git", side_effect=truncate_listing):
                with self.assertRaisesRegex(store.StoreError, "unterminated fragment tree listing"):
                    store.load_ref(repo.root, "HEAD", strict=True)

    def test_strict_ref_read_distinguishes_absent_and_malformed_legacy_list(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Repo(Path(tmp))
            legacy = repo.root / store.LEGACY_LIST
            legacy.parent.mkdir()
            legacy.write_text("{", encoding="utf-8")
            repo.commit("malformed legacy list")
            with self.assertRaisesRegex(store.StoreError, store.LEGACY_LIST.as_posix()):
                store.load_ref(repo.root, "HEAD", strict=True)
            legacy.unlink()
            repo.commit("no manifest")
            self.assertIsNone(store.load_ref(repo.root, "HEAD", strict=True))


class GitBatchTransportTests(unittest.TestCase):
    def test_large_batch_uses_file_stdin_and_captures_raw_output(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Repo(Path(tmp))
            repo.git("config", "core.bigFileThreshold", "64k")
            payload = bytes(range(256)) * 8192
            blob = subprocess.run(
                ["git", "-C", str(repo.root), "hash-object", "-w", "--stdin"],
                input=payload, capture_output=True, env=GIT_ENV, check=True,
            ).stdout.strip()
            missing = b"0" * len(blob)
            request = blob + b"\n" + (missing + b"\n") * 32_768
            header = blob + b" blob " + str(len(payload)).encode("ascii") + b"\n"
            original_popen = subprocess.Popen

            def observe_popen(*args, **kwargs):
                stdin = kwargs["stdin"]
                self.assertNotEqual(stdin, subprocess.PIPE)
                self.assertTrue(stat.S_ISREG(os.fstat(stdin.fileno()).st_mode))
                self.assertEqual(kwargs["stdout"], subprocess.PIPE)
                self.assertEqual(kwargs["stderr"], subprocess.PIPE)
                return original_popen(*args, **kwargs)

            bounded_run = partial(subprocess.run, timeout=30)
            with mock.patch.object(subprocess, "run", bounded_run), \
                    mock.patch.object(subprocess, "Popen", side_effect=observe_popen) as popen:
                result = store._git(repo.root, "cat-file", "--batch", stdin=request, env=GIT_ENV)
            self.assertEqual(result.returncode, 0)
            self.assertEqual(result.stderr, b"")
            self.assertEqual(result.stdout, header + payload + b"\n" + (missing + b" missing\n") * 32_768)
            popen.assert_called_once()

    def test_batch_preserves_git_failure_status_and_stderr(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            missing = Path(tmp) / "missing"
            request = b"HEAD\n"
            expected = subprocess.run(["git", "-C", str(missing), "cat-file", "--batch"],
                                      input=request, capture_output=True, env=GIT_ENV)
            actual = store._git(missing, "cat-file", "--batch", stdin=request, env=GIT_ENV)
            self.assertNotEqual(expected.returncode, 0)
            self.assertTrue(expected.stderr)
            self.assertEqual((actual.args, actual.returncode, actual.stdout, actual.stderr),
                             (expected.args, expected.returncode, expected.stdout, expected.stderr))

    def test_batch_does_not_start_git_when_spooling_fails(self) -> None:
        stdin = b"HEAD\n"
        for operation in ("allocate", "write", "short write", "seek"):
            with self.subTest(operation=operation):
                error = OSError(errno.ENOSPC, "disk full")
                spool = mock.MagicMock()
                request = spool.__enter__.return_value
                request.write.return_value = len(stdin)
                if operation == "short write":
                    request.write.return_value = len(stdin) - 1
                elif operation == "write":
                    request.write.side_effect = error
                elif operation == "seek":
                    request.seek.side_effect = error

                with mock.patch.object(tempfile, "TemporaryFile", return_value=spool,
                                       side_effect=error if operation == "allocate" else None) as temp, \
                        mock.patch.object(subprocess, "run") as run:
                    detail = "wrote 4 of 5 bytes" if operation == "short write" else "disk full"
                    with self.assertRaisesRegex(store.StoreError, f"cannot spool git cat-file --batch request: .*{detail}"):
                        store._git(Path("."), "cat-file", "--batch", stdin=stdin, env=GIT_ENV)
                temp.assert_called_once_with(buffering=0)
                run.assert_not_called()
                if operation != "allocate":
                    spool.__exit__.assert_called_once()


class MergeTests(unittest.TestCase):
    """Two independent PRs each add one test, next to each other in name order."""

    def merge_two_additions(self, layout: str) -> tuple[subprocess.CompletedProcess, Repo]:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        repo = Repo(Path(tmp.name))
        target = repo.root / (store.FRAGMENT_DIR if layout == "fragments" else store.LEGACY_LIST)

        def write(doc: dict) -> None:
            store.write_path(target, doc)

        base = sample_doc()
        write(base)
        repo.commit("base")
        for branch, name in (("pr-a", "bravo-two"), ("pr-b", "bravo-three")):
            repo.git("checkout", "-q", "-b", branch, "main")
            doc = sample_doc()
            doc["tests"][name] = entry(name)
            write(doc)
            repo.commit(f"add {name}")
        repo.git("checkout", "-q", "pr-a")
        return repo.git("merge", "--no-edit", "-q", "pr-b", check=False), repo

    def test_independent_additions_merge_cleanly_with_fragments(self) -> None:
        merged, repo = self.merge_two_additions("fragments")
        self.assertEqual(merged.returncode, 0, merged.stdout + merged.stderr)
        doc = store.load(repo.root)
        self.assertIn("bravo-two", doc["tests"])
        self.assertIn("bravo-three", doc["tests"])
        expected = sample_doc()
        expected["tests"].update({"bravo-two": entry("bravo-two"), "bravo-three": entry("bravo-three")})
        self.assertEqual(doc, expected)

    def test_negative_control_the_single_file_conflicts(self) -> None:
        """The same two additions conflict in the single-file layout; if they
        did not, the test above would prove nothing."""
        merged, repo = self.merge_two_additions("legacy")
        self.assertNotEqual(merged.returncode, 0, "the single-file layout merged cleanly; "
                            "the scenario no longer reproduces the conflict")
        self.assertIn("CONFLICT", merged.stdout + merged.stderr)
        repo.git("merge", "--abort", check=False)


if __name__ == "__main__":
    unittest.main()
