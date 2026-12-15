#!/usr/bin/env python3
"""Tests for hotspot_edit_guard.py against real git repositories."""
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "hotspot_edit_guard.py"
sys.path.insert(0, str(HERE))
import hotspot_edit_guard as guard  # noqa: E402

GIT_ENV = {"PATH": "/usr/bin:/bin:/opt/homebrew/bin:/usr/local/bin", "HOME": "/nonexistent",
           "GIT_CONFIG_NOSYSTEM": "1", "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@t",
           "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@t"}
AGGREGATE = "test/ctest_script_inputs.json"
ENFORCED_CONFIG = """[auto_merge]
reviewer_signers = ["pulp-review"]
review_items_check = "review-items"   # the items job
review_items_workflow = ".github/workflows/review-items.yml"

[auto_merge.reviewer_signer_identities]

[governance]
required_status_checks = ["macos", "review-verdict"]
"""
PIN = "44721a9f214e7836073165f66aa7bd9d26ec014d"
ITEMS_WORKFLOW = "jobs:\n  review-items:\n    name: review-items\n"
VERDICT_YML = ("steps:\n  - uses: actions/checkout@v7\n    with:\n"
               "      repository: danielraffel/Shipyard\n      # pinned\n      ref: " + PIN + "\n")


def enable_gate(repo, pins=(PIN,), verdict=VERDICT_YML, items=ITEMS_WORKFLOW) -> None:
    """The files that make review-item enforcement verifiable at a revision."""
    repo.write(".github/workflows/review-items.yml", items)
    repo.write(".github/workflows/review-verdict.yml", verdict)
    repo.write("tools/scripts/review_items_capable_pins.json", json.dumps({"pins": list(pins)}))
FRAGMENT = "test/ctest_script_inputs/tests/alpha.json"


class Repo:
    def __init__(self, root: Path) -> None:
        self.root = root
        self.git("init", "-q", "-b", "main")
        self.write(guard.REGISTRY.as_posix(), (HERE / "hotspot_edit_guard.json").read_text(encoding="utf-8"))

    def git(self, *args: str) -> subprocess.CompletedProcess:
        return subprocess.run(["git", "-C", str(self.root), *args], env=GIT_ENV, capture_output=True,
                              text=True, encoding="utf-8", check=True)

    def write(self, rel: str, text: str) -> None:
        p = self.root / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text, encoding="utf-8")

    def commit(self, msg: str, *paths: str) -> None:
        self.git("add", "--all", "--", *paths)
        self.git("commit", "-q", "-m", msg)

    def run(self, *args: str, env: dict | None = None) -> subprocess.CompletedProcess:
        return subprocess.run([sys.executable, str(SCRIPT), "--root", str(self.root), *args],
                              capture_output=True, text=True, encoding="utf-8", env={**GIT_ENV, **(env or {})}, timeout=60)


def repo_with_aggregate(tmp: str) -> Repo:
    """main as it was before the split: the single aggregate file."""
    repo = Repo(Path(tmp))
    repo.write(AGGREGATE, json.dumps({"tests": {"alpha": {}}}) + "\n")
    repo.commit("base", ".")
    repo.git("branch", "base-ref")
    return repo


class GuardTests(unittest.TestCase):
    def test_modifying_the_aggregate_is_refused_and_names_the_fragments(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = repo_with_aggregate(tmp)
            repo.write(AGGREGATE, json.dumps({"tests": {"alpha": {}, "bravo": {}}}) + "\n")
            repo.commit("hand edit", AGGREGATE)
            proc = repo.run("--base", "base-ref")
            self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
            self.assertIn(f"file={AGGREGATE}; cause_class=HOTSPOT_AGGREGATE_EDIT", proc.stdout)
            self.assertIn("test/ctest_script_inputs/", proc.stdout)
            self.assertIn("script_test_inputs.py", proc.stdout)

    def test_an_uncommitted_edit_is_refused_too(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = repo_with_aggregate(tmp)
            repo.write(AGGREGATE, "{}\n")
            self.assertEqual(repo.run("--base", "base-ref").returncode, 1)

    def test_deleting_the_aggregate_and_writing_fragments_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = repo_with_aggregate(tmp)
            repo.git("rm", "-q", AGGREGATE)
            repo.write(FRAGMENT, "{}\n")
            repo.commit("split", "test")
            proc = repo.run("--base", "base-ref")
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("OK", proc.stdout)

    def test_re_adding_the_aggregate_after_the_split_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = repo_with_aggregate(tmp)
            repo.git("rm", "-q", AGGREGATE)
            repo.write(FRAGMENT, "{}\n")
            repo.commit("split", "test")
            repo.git("branch", "-f", "base-ref", "HEAD")
            repo.write(AGGREGATE, "{}\n")
            repo.commit("tool writes the old single file", AGGREGATE)
            proc = repo.run("--base", "base-ref")
            self.assertEqual(proc.returncode, 1, proc.stdout)
            self.assertIn("re-added", proc.stdout)

    def test_a_fragment_edit_and_unrelated_edits_pass(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = repo_with_aggregate(tmp)
            repo.write(FRAGMENT, "{}\n")
            repo.write("README.md", "x\n")
            repo.commit("normal change", ".")
            self.assertEqual(repo.run("--base", "base-ref").returncode, 0)

    def test_the_base_is_the_merge_base_not_the_moving_tip(self) -> None:
        """main editing the aggregate after the branch point is not this branch's edit."""
        with tempfile.TemporaryDirectory() as tmp:
            repo = repo_with_aggregate(tmp)
            repo.git("checkout", "-q", "-b", "pr")
            repo.write("README.md", "x\n")
            repo.commit("pr", "README.md")
            repo.git("checkout", "-q", "main")
            repo.write(AGGREGATE, "{}\n")
            repo.commit("main moves", AGGREGATE)
            repo.git("checkout", "-q", "pr")
            self.assertEqual(repo.run("--base", "main").returncode, 0)

    def test_a_merge_checkout_resolves_its_first_parent(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = repo_with_aggregate(tmp)
            repo.git("checkout", "-q", "-b", "pr")
            repo.write(AGGREGATE, "{}\n")
            repo.commit("pr edits", AGGREGATE)
            repo.git("checkout", "-q", "main")
            repo.write("README.md", "x\n")
            repo.commit("main", "README.md")
            repo.git("merge", "-q", "--no-ff", "--no-edit", "pr")
            proc = repo.run(env={"GITHUB_EVENT_NAME": "pull_request"})
            self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
            self.assertIn("HEAD^1", proc.stdout)

    def test_no_base_and_a_bad_registry_are_errors_not_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = repo_with_aggregate(tmp)
            self.assertEqual(repo.run().returncode, 2)  # no origin/main, no event
            skipped = repo.run("--skip-without-base")
            self.assertEqual(skipped.returncode, 77)
            self.assertIn("SKIPPED", skipped.stdout)
            repo.write(guard.REGISTRY.as_posix(), json.dumps({"schema": "nope"}))
            self.assertEqual(repo.run("--base", "base-ref").returncode, 2)

    def test_adding_a_catalog_fingerprint_literal_is_refused(self) -> None:
        """A literal-pattern hotspot refuses the added line, not the file."""
        catalog = "tools/scripts/agent_capability_catalog_signal.py"
        row = 'binding(include="pulp/signal/x.hpp",\n'
        with tempfile.TemporaryDirectory() as tmp:
            repo = repo_with_aggregate(tmp)
            repo.write(catalog, row + '        header_fingerprint="sha256:' + "0" * 64 + '",\n)\n')
            repo.commit("old layout", catalog)
            repo.git("branch", "-f", "base-ref", "HEAD")
            # Deleting the literal (the migration) and unrelated catalog edits pass.
            repo.write(catalog, row + ")\n# another row\n")
            repo.commit("migrate", catalog)
            proc = repo.run("--base", "base-ref")
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            repo.git("branch", "-f", "base-ref", "HEAD")
            # Re-adding one, committed or not, is refused and names the fragments.
            repo.write(catalog, row + '        header_fingerprint="sha256:' + "1" * 64 + '",\n)\n')
            proc = repo.run("--base", "base-ref")
            self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
            self.assertIn(f"file={catalog}; cause_class=HOTSPOT_LITERAL_EDIT", proc.stdout)
            self.assertIn("tools/agent-capabilities/fingerprints/", proc.stdout)
            repo.commit("re-add", catalog)
            self.assertEqual(repo.run("--base", "base-ref").returncode, 1)
            # The same line in a file the glob does not match is not this hotspot.
            other = "tools/scripts/agent_capability_registry_types.py"
            repo.write(other, "    header_fingerprint: str | None = None,\n")
            repo.commit("unrelated", other)
            repo.git("branch", "-f", "base-ref", "HEAD~1")
            proc = repo.run("--base", "base-ref")
            self.assertNotIn(other, proc.stdout)

    def test_a_new_registration_block_in_the_mac_platform_manifest_is_refused(self) -> None:
        """Appending a block there is what made two pull requests conflict; a
        fragment is the way to add one, and an edit to an existing block passes."""
        manifest = "test/cmake/mac_platform_tests.cmake"
        block = "if(APPLE)\n    pulp_add_test_suite(pulp-test-a\n        SOURCES a.mm)\nendif()\n"
        with tempfile.TemporaryDirectory() as tmp:
            repo = repo_with_aggregate(tmp)
            repo.write(manifest, block)
            repo.commit("old layout", manifest)
            repo.git("branch", "-f", "base-ref", "HEAD")
            repo.write(manifest, block.replace("SOURCES a.mm", "SOURCES a.mm b.mm"))
            repo.commit("edit an existing block", manifest)
            self.assertEqual(repo.run("--base", "base-ref").returncode, 0)
            repo.write(manifest, block + block.replace("pulp-test-a", "pulp-test-b"))
            repo.commit("append a block", manifest)
            proc = repo.run("--base", "base-ref")
            self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
            self.assertIn(f"file={manifest}; cause_class=HOTSPOT_LITERAL_EDIT", proc.stdout)
            self.assertIn("test/cmake/fragments/", proc.stdout)
            # The fragment itself is not a hotspot.
            repo.git("reset", "-q", "--hard", "base-ref")
            repo.write("test/cmake/fragments/mac-b.cmake", block)
            repo.commit("fragment", "test/cmake/fragments")
            self.assertEqual(repo.run("--base", "base-ref").returncode, 0)

    def test_a_bad_added_line_pattern_is_a_registry_error(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = repo_with_aggregate(tmp)
            repo.write(guard.REGISTRY.as_posix(), json.dumps({
                "schema": guard.SCHEMA,
                "hotspots": [{"path": "a/*.py", "fragments": "f/", "writer": "w",
                              "added_line_pattern": "("}]}))
            self.assertEqual(repo.run("--base", "base-ref").returncode, 2)

    def test_the_checked_in_registry_is_valid_and_its_fragments_exist(self) -> None:
        root = HERE.parents[1]
        for spot in guard.load_registry(root):
            if spot.get("mode") == "serialized":
                self.assertTrue((root / spot["path"]).is_file())
                continue
            self.assertTrue((root / spot["fragments"]).is_dir(),
                            f"{spot['path']} is registered but {spot['fragments']} does not exist: "
                            "register a hotspot only once its fragments exist")
            self.assertFalse((root / spot["path"]).exists(), f"{spot['path']} is back beside its fragments")

    def _serialized_repo(self, tmp: str, enforced: bool = True) -> tuple[Repo, str, Path]:
        """A base with one serialized hotspot; `enforced` sets the base's
        review-item keys, so Shipyard's rule (not this guard) enforces items."""
        repo = Repo(Path(tmp))
        serialized = "docs/status/consumption-profiles.json"
        repo.write(serialized, "{}\n")
        repo.write(".shipyard/config.toml", ENFORCED_CONFIG if enforced else "[auto_merge]\n")
        if enforced:
            enable_gate(repo)
        repo.commit("base", ".")
        repo.git("branch", "base-ref")
        registry = Path(tmp) / "registry.json"
        registry.write_text(json.dumps({
            "schema": guard.SCHEMA,
            "hotspots": [{
                "mode": "serialized", "path": serialized,
                "writer": "single owner",
            }],
        }), encoding="utf-8")
        return repo, serialized, registry

    def _items(self, repo: Repo, registry: Path, env: dict | None = None,
               policy_ref: str = "base-ref", base: str = "base-ref"
               ) -> tuple[subprocess.CompletedProcess, list[dict]]:
        out = repo.root.parent / "review-items.json"
        res = repo.run("--base", base, "--policy-ref", policy_ref, "--registry", str(registry),
                       "--review-items-json", str(out), env=env)
        items = json.loads(out.read_text(encoding="utf-8"))["items"] if out.exists() else []
        return res, items

    def test_serialized_hotspot_without_a_trailer_is_a_review_item_not_a_failure(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo, serialized, registry = self._serialized_repo(tmp)
            repo.write(serialized, "{\"changed\": true}\n")
            repo.commit("regenerate", serialized)
            res, items = self._items(repo, registry)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("SERIALIZED_HOTSPOT_EDIT", res.stdout)
            self.assertIn("NEEDS REVIEWER ACKNOWLEDGEMENT", res.stdout)
            self.assertIn("accept-review-item: hotspot:" + serialized, res.stdout)
            self.assertEqual([(i["id"], i["change"], i["author_note"]) for i in items],
                             [("hotspot:" + serialized, "changed", None)])
            self.assertNotIn("accepted_by", items[0])
            # A process env var is invisible to CI and to a reviewer; it changes nothing.
            _, env_items = self._items(repo, registry, env={"PULP_ALLOW_SERIALIZED_HOTSPOT": "1"})
            self.assertEqual(env_items, items)

    def test_deleting_a_serialized_hotspot_is_a_review_item(self) -> None:
        # Unlike a fragment-mode aggregate, whose deletion is its migration, a
        # serialized aggregate has one writer: removing it is a change to it.
        with tempfile.TemporaryDirectory() as tmp:
            repo, serialized, registry = self._serialized_repo(tmp)
            repo.git("rm", "-q", serialized)
            repo.git("commit", "-q", "-m", "drop the census")
            res, items = self._items(repo, registry)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("change=deleted", res.stdout)
            self.assertEqual([(i["id"], i["change"]) for i in items],
                             [("hotspot:" + serialized, "deleted")])

    def test_renaming_a_serialized_hotspot_away_is_a_review_item(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo, serialized, registry = self._serialized_repo(tmp)
            repo.git("mv", serialized, "docs/status/elsewhere.json")
            repo.git("commit", "-q", "-m", "move the census")
            _, items = self._items(repo, registry)
            self.assertEqual([(i["id"], i["change"]) for i in items],
                             [("hotspot:" + serialized, "deleted")])

    def test_a_fragment_hotspot_edit_still_fails_beside_a_serialized_item(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo, serialized, registry = self._serialized_repo(tmp)
            spots = json.loads(registry.read_text(encoding="utf-8"))
            spots["hotspots"].append({"path": AGGREGATE, "fragments": "test/ctest_script_inputs/",
                                      "writer": "w"})
            registry.write_text(json.dumps(spots), encoding="utf-8")
            repo.write(serialized, "{\"changed\": true}\n")
            repo.write(AGGREGATE, "{}\n")
            repo.commit("regenerate and hand edit", serialized, AGGREGATE)
            res, items = self._items(repo, registry)
            self.assertEqual(res.returncode, 1, res.stdout + res.stderr)
            self.assertIn("HOTSPOT_AGGREGATE_EDIT", res.stdout)
            self.assertEqual([i["id"] for i in items], ["hotspot:" + serialized])

    def test_a_serialized_hotspot_trailer_is_context_not_an_acceptance(self) -> None:
        # Commit text is written by the author; only the reviewer accepts an item.
        with tempfile.TemporaryDirectory() as tmp:
            repo, serialized, registry = self._serialized_repo(tmp)
            repo.write(serialized, "{\"changed\": true}\n")
            repo.commit("regenerate census\n\nSerialized-Hotspot: " + serialized
                        + " reason=single writer for the census refresh", serialized)
            res, items = self._items(repo, registry)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("author_note=single writer for the census refresh", res.stdout)
            self.assertIn("NEEDS REVIEWER ACKNOWLEDGEMENT", res.stdout)
            self.assertIn("accept-review-item: hotspot:" + serialized, res.stdout)
            self.assertEqual([(i["id"], i["author_note"]) for i in items],
                             [("hotspot:" + serialized, "single writer for the census refresh")])

    def test_a_serialized_hotspot_note_needs_a_reason_and_the_exact_path(self) -> None:
        for trailer in ("Serialized-Hotspot: docs/status/consumption-profiles.json",
                        "Serialized-Hotspot: docs/status/consumption-profiles.json reason=",
                        "Serialized-Hotspot: docs/status/other.json reason=wrong file"):
            with self.subTest(trailer=trailer), tempfile.TemporaryDirectory() as tmp:
                repo, serialized, registry = self._serialized_repo(tmp)
                repo.write(serialized, "{\"changed\": true}\n")
                repo.commit("regenerate\n\n" + trailer, serialized)
                _, items = self._items(repo, registry)
                self.assertEqual([i["author_note"] for i in items], [None])

    def test_a_serialized_hotspot_note_on_the_base_side_is_not_read(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo, serialized, registry = self._serialized_repo(tmp)
            repo.git("checkout", "-q", "base-ref")
            repo.git("commit", "-q", "--allow-empty", "-m", "main\n\nSerialized-Hotspot: "
                     + serialized + " reason=someone else's refresh")
            repo.git("checkout", "-q", "-b", "topic", "HEAD~1")
            repo.write(serialized, "{\"changed\": true}\n")
            repo.commit("regenerate", serialized)
            _, items = self._items(repo, registry)
            self.assertEqual([i["author_note"] for i in items], [None])

    def test_without_the_base_keys_a_serialized_change_still_fails(self) -> None:
        # Nothing enforces an item until the base sets both keys, so the guard
        # keeps refusing the change rather than passing an unread item.
        with tempfile.TemporaryDirectory() as tmp:
            repo, serialized, registry = self._serialized_repo(tmp, enforced=False)
            repo.write(serialized, "{\"changed\": true}\n")
            repo.commit("regenerate", serialized)
            res, items = self._items(repo, registry)
            self.assertEqual(res.returncode, 1, res.stdout + res.stderr)
            self.assertIn("Serialized-Hotspot: " + serialized, res.stdout)
            self.assertNotIn("NEEDS REVIEWER ACKNOWLEDGEMENT", res.stdout)
            self.assertEqual([i["id"] for i in items], ["hotspot:" + serialized])

    def test_without_the_base_keys_the_writer_line_admits_the_change(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo, serialized, registry = self._serialized_repo(tmp, enforced=False)
            repo.write(serialized, "{\"changed\": true}\n")
            repo.commit("regenerate\n\nSerialized-Hotspot: " + serialized + " reason=census owner",
                        serialized)
            res, _ = self._items(repo, registry)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("reason=census owner; accepted", res.stdout)

    def test_a_branch_cannot_turn_enforcement_on_in_its_own_config(self) -> None:
        # The switch is read from the base revision: a branch that adds the keys
        # to its own copy would otherwise pass an item nothing reads.
        with tempfile.TemporaryDirectory() as tmp:
            repo, serialized, registry = self._serialized_repo(tmp, enforced=False)
            repo.write(".shipyard/config.toml", ENFORCED_CONFIG)
            repo.write(serialized, "{\"changed\": true}\n")
            repo.commit("regenerate and enable items", serialized, ".shipyard/config.toml")
            res, _ = self._items(repo, registry)
            self.assertEqual(res.returncode, 1, res.stdout + res.stderr)

    def test_enforcement_needs_both_keys_set_in_the_auto_merge_table(self) -> None:
        cases = {
            "both": (ENFORCED_CONFIG, True),
            "one key": ('[auto_merge]\nreview_items_check = "review-items"\n', False),
            "empty value": ('[auto_merge]\nreview_items_check = ""\n'
                            'review_items_workflow = ".github/workflows/review-items.yml"\n', False),
            "other table": ('[auto_merge]\n[other]\nreview_items_check = "review-items"\n'
                            'review_items_workflow = ".github/workflows/review-items.yml"\n', False),
            "commented out": ('[auto_merge]\n# review_items_check = "review-items"\n'
                              'review_items_workflow = ".github/workflows/review-items.yml"\n', False),
        }
        for name, (config, expected) in cases.items():
            with self.subTest(name), tempfile.TemporaryDirectory() as tmp:
                repo = Repo(Path(tmp))
                repo.write(".shipyard/config.toml", config)
                enable_gate(repo)
                repo.commit("base", ".")
                self.assertIs(guard.review_items_enforced(repo.root, "HEAD"), expected)
        with tempfile.TemporaryDirectory() as tmp:
            repo = Repo(Path(tmp))
            repo.commit("no config", ".")
            self.assertFalse(guard.review_items_enforced(repo.root, "HEAD"))

    def test_policy_states_separate_unreadable_from_pre_activation(self) -> None:
        cases = {
            "enforced": (ENFORCED_CONFIG, guard.ENFORCED),
            "keys absent": ("[auto_merge]\n", guard.PRE_ACTIVATION),
            "no table": ('[other]\nx = 1\n', guard.PRE_ACTIVATION),
            "invalid toml": ('[auto_merge\nreview_items_check = "a"\n', guard.UNREADABLE),
            "wrong type": ('[auto_merge]\nreview_items_check = 1\n'
                           'review_items_workflow = "w"\n', guard.UNREADABLE),
            "table is a string": ('auto_merge = "x"\n', guard.UNREADABLE),
            "key text inside a value": ('[auto_merge]\nnote = """\nreview_items_check = "a"\n'
                                        'review_items_workflow = "b"\n"""\n', guard.PRE_ACTIVATION),
        }
        for name, (config, expected) in cases.items():
            with self.subTest(name), tempfile.TemporaryDirectory() as tmp:
                repo = Repo(Path(tmp))
                repo.write(".shipyard/config.toml", config)
                enable_gate(repo)
                repo.commit("base", ".")
                self.assertEqual(guard.review_items_policy(repo.root, "HEAD"), expected)
        with tempfile.TemporaryDirectory() as tmp:
            repo = Repo(Path(tmp))
            repo.commit("no config", ".")
            self.assertEqual(guard.review_items_policy(repo.root, "HEAD"), guard.UNREADABLE)
            self.assertEqual(guard.review_items_policy(repo.root, "no-such-ref"), guard.UNREADABLE)

    def test_keys_alone_do_not_activate_enforcement(self) -> None:
        # r3-f2: two keys are not proof that a gate decides items. Each missing
        # piece of the gate keeps the policy pre-activation (the hard guard).
        gates = {
            "pin predates items": dict(pins=()),
            "pin differs": dict(pins=("0" * 40,)),
            "verdict workflow has no pin": dict(verdict="steps: []\n"),
            "items job missing": dict(items="jobs:\n  other:\n    name: other\n"),
        }
        for name, kw in gates.items():
            with self.subTest(name), tempfile.TemporaryDirectory() as tmp:
                repo = Repo(Path(tmp))
                repo.write(".shipyard/config.toml", ENFORCED_CONFIG)
                enable_gate(repo, **kw)
                repo.commit("base", ".")
                self.assertEqual(guard.review_items_policy(repo.root, "HEAD"), guard.PRE_ACTIVATION)
        with self.subTest("not required"), tempfile.TemporaryDirectory() as tmp:
            repo = Repo(Path(tmp))
            repo.write(".shipyard/config.toml",
                       ENFORCED_CONFIG.replace('["macos", "review-verdict"]', '["macos"]'))
            enable_gate(repo)
            repo.commit("base", ".")
            self.assertEqual(guard.review_items_policy(repo.root, "HEAD"), guard.PRE_ACTIVATION)
        with self.subTest("no pins file"), tempfile.TemporaryDirectory() as tmp:
            repo = Repo(Path(tmp))
            repo.write(".shipyard/config.toml", ENFORCED_CONFIG)
            enable_gate(repo)
            (repo.root / "tools/scripts/review_items_capable_pins.json").unlink()
            repo.commit("base", ".")
            self.assertEqual(guard.review_items_policy(repo.root, "HEAD"), guard.PRE_ACTIVATION)

    def test_a_merge_group_that_registers_and_edits_a_path_fails_closed(self) -> None:
        # r3-f3: the items job runs on pull requests only, so a batch that adds
        # a path to the registry and edits it is covered by no entry's item.
        with tempfile.TemporaryDirectory() as tmp:
            repo, serialized, registry = self._serialized_repo(tmp)
            repo.git("branch", "-f", "base-ref")
            base_registry = json.loads((repo.root / guard.REGISTRY).read_text(encoding="utf-8"))
            (repo.root / guard.REGISTRY).write_text(json.dumps(
                {"schema": guard.SCHEMA, "hotspots": [{"mode": "serialized", "path": serialized,
                                                      "writer": "w"}]}), encoding="utf-8")
            repo.commit("base registry", guard.REGISTRY.as_posix())
            repo.git("branch", "-f", "base-ref")
            new = "docs/status/new-aggregate.json"
            repo.write(new, "{}\n")
            repo.commit("add file", new)
            repo.git("branch", "-f", "base-ref")
            doc = json.loads((repo.root / guard.REGISTRY).read_text(encoding="utf-8"))
            doc["hotspots"].append({"mode": "serialized", "path": new, "writer": "w"})
            (repo.root / guard.REGISTRY).write_text(json.dumps(doc), encoding="utf-8")
            repo.write(new, "{\"edited\": 1}\n")
            repo.commit("register and edit", guard.REGISTRY.as_posix(), new)
            args = ("--base", "base-ref", "--policy-ref", "base-ref")
            res = repo.run(*args, env={"GITHUB_EVENT_NAME": "merge_group"})
            self.assertEqual(res.returncode, 1, res.stdout + res.stderr)
            self.assertIn("MERGE_GROUP_REGISTRY_CONFLICT", res.stdout)
            # As a pull request the same range is a review item, not a failure.
            res = repo.run(*args)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

    def test_an_unreadable_policy_is_refused_and_no_trailer_clears_it(self) -> None:
        # r2-f3: a failed policy read is unknown, not disabled; a trailer the
        # author writes must not turn it into success.
        with tempfile.TemporaryDirectory() as tmp:
            repo, serialized, registry = self._serialized_repo(tmp, enforced=False)
            repo.write(serialized, "{\"changed\": true}\n")
            repo.commit("regenerate\n\nSerialized-Hotspot: " + serialized + " reason=census owner",
                        serialized)
            for ref in ("no-such-ref",):
                res, items = self._items(repo, registry, policy_ref=ref)
                self.assertEqual(res.returncode, 1, res.stdout + res.stderr)
                self.assertIn("POLICY_UNREADABLE", res.stdout)
                self.assertNotIn("accepted", res.stdout)
                self.assertEqual([i["id"] for i in items], ["hotspot:" + serialized])
            # The confirmed pre-activation policy still admits the writer line.
            res, _ = self._items(repo, registry)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

    def test_the_policy_comes_from_the_protected_ref_not_the_diff_base(self) -> None:
        # r2-f7: the diff base can be a topic base or a queue entry's base that
        # disagrees with protected main on whether items are enforced.
        with tempfile.TemporaryDirectory() as tmp:
            repo, serialized, registry = self._serialized_repo(tmp, enforced=False)
            repo.git("branch", "protected")
            repo.write(".shipyard/config.toml", ENFORCED_CONFIG)
            repo.commit("topic base enables items", ".shipyard/config.toml")
            repo.git("branch", "topic-base")
            repo.write(serialized, "{\"changed\": true}\n")
            repo.commit("regenerate", serialized)
            res, _ = self._items(repo, registry, base="topic-base", policy_ref="protected")
            self.assertEqual(res.returncode, 1, res.stdout + res.stderr)
            self.assertNotIn("NEEDS REVIEWER ACKNOWLEDGEMENT", res.stdout)

    def test_a_serialized_hotspot_cannot_have_an_added_line_pattern(self) -> None:
        # r2-f8: the pattern branch skips deletion and rename-away, so the
        # registry shape is rejected rather than half-enforced.
        with tempfile.TemporaryDirectory() as tmp:
            repo, serialized, registry = self._serialized_repo(tmp)
            doc = json.loads(registry.read_text(encoding="utf-8"))
            doc["hotspots"][0]["path"] = "docs/status/*.json"
            doc["hotspots"][0]["added_line_pattern"] = "x"
            registry.write_text(json.dumps(doc), encoding="utf-8")
            with self.assertRaises(ValueError):
                guard.load_registry(repo.root, registry)
            repo.git("rm", "-q", serialized)
            repo.git("commit", "-q", "-m", "drop")
            res, _ = self._items(repo, registry)
            self.assertEqual(res.returncode, 2, res.stdout + res.stderr)

    def test_review_items_for_range_matches_the_cli(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo, serialized, registry = self._serialized_repo(tmp)
            repo.write(serialized, "{\"changed\": true}\n")
            repo.commit("regenerate", serialized)
            items, refusals = guard.review_items_for_range(repo.root, "base-ref", "HEAD", registry)
            self.assertEqual([i["id"] for i in items], ["hotspot:" + serialized])
            self.assertEqual(refusals, [])


if __name__ == "__main__":
    unittest.main()
