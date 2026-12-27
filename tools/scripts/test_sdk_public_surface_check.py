#!/usr/bin/env python3
"""Regression tests for the source SDK public-surface policy."""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
CHECKER_PATH = ROOT / "tools/scripts/sdk_public_surface_check.py"
sys.path.insert(0, str(CHECKER_PATH.parent))
sys.path.insert(0, str(ROOT / "tools" / "ci"))
import sdk_public_surface_check as gate
import source_selftests as lane

CENSUS = "docs/status/consumption-profiles.json"
DECLARED_SCRIPT_INPUTS = (
    "docs/reference/cli.md", "docs/reference/sdk-public-surface.md",
    "docs/policies/agent-contribution-rules.md", ".github/workflows/version-skill-check.yml",
    ".github/workflows/vellum-trusted-gate.yml", "tools/scripts/resolve_classify_base.py",
)


class FixtureRevision(gate.Revision):
    """Freeze regular fixture files for policy cases independent of Git history."""

    def __init__(self, root: Path):
        self._files = {p.relative_to(root).as_posix(): p.read_bytes()
                       for directory in root.iterdir() if directory.name != ".git"
                       for p in directory.rglob("*") if p.is_file()}
        self._entries = {path: gate.TreeEntry(path, "100644", "blob", hashlib.sha256(data).hexdigest())
                         for path, data in self._files.items()}

    def bytes(self, path: str) -> bytes:
        return self._files[path]


class SdkPublicSurfaceCheckTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # Copy a small committed tree, including its Git index, per test. This
        # keeps cases independent without rebuilding the same history each time.
        seed = tempfile.TemporaryDirectory()
        cls.addClassCleanup(seed.cleanup)
        cls.template = Path(seed.name)
        cls.env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        cls.env.update({"GIT_CONFIG_NOSYSTEM": "1", "GIT_CONFIG_GLOBAL": str(cls.template / "empty-config")})
        clean = patch.dict(os.environ, cls.env, clear=True)
        clean.start()
        cls.addClassCleanup(clean.stop)
        builder = cls()
        builder.root = cls.template
        builder._create_fixture()
        cls.headers, cls.base = builder.headers, builder.base
        cls.before = FixtureRevision(cls.template)

    def setUp(self):
        case = tempfile.TemporaryDirectory()
        self.addCleanup(case.cleanup)
        self.root = Path(case.name)
        shutil.copytree(self.template, self.root, dirs_exist_ok=True)
        self.policy = json.loads((self.root / gate.POLICY).read_text(encoding="utf-8"))

    def _create_fixture(self):
        self.headers = {
            "fixture/audio/include": "pulp/audio/one.hpp",
            "fixture/view/audio/include": "pulp/view/audio/two.hpp",
        }
        for root, name in self.headers.items():
            self._write(f"{root}/{name}", "namespace pulp { struct Neutral {}; }\n")
        self._write("fixture/audio/include/pulp/audio/forge_contract.hpp", "namespace pulp { struct NeutralForge {}; }\n")
        inventory = {"public_headers_by_root": {root: [name] for root, name in self.headers.items()}}
        inventory["public_headers_by_root"]["fixture/audio/include"].append("pulp/audio/forge_contract.hpp")
        self._write(CENSUS, json.dumps(inventory))
        self.policy = {
            "schema_version": 1,
            "public_header_roots": [key + "/" + name.split("/")[0] for key, name in self.headers.items()],
            "inventory": CENSUS,
            "inventory_root_aliases": {},
            "inventory_exceptions": [],
            "product_terms": ["physical studio", "private product", "forge"],
        }
        self._write(gate.POLICY, json.dumps(self.policy))
        self._write("tools/scripts/sdk_public_surface_check.py", CHECKER_PATH.read_text(encoding="utf-8"))
        self._git("init", "--template=", "-q")
        self._git("config", "user.email", "test@example.invalid")
        self._git("config", "user.name", "SDK test")
        self._commit("base")
        self.base = self._git("rev-parse", "HEAD").strip()

    def _git(self, *args: str, stdin: str | None = None) -> str:
        result = subprocess.run(["git", *args], cwd=self.root, text=True, encoding="utf-8",
                                errors="replace", env=self.env, input=stdin, capture_output=True, check=True)
        return result.stdout

    def _write(self, relative: str, text: str) -> None:
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def _commit(self, message: str) -> None:
        self._git("add", ".")
        self._git("commit", "-qm", message)

    def _check(self) -> list[str]:
        return gate.check(self.root, base=self.base, candidate="HEAD")

    def _check_content(self) -> list[str]:
        # Modes, history, the workflow and dirty files use the real Git adapter.
        return gate._compare(FixtureRevision(self.root), self.before)

    def _inventory(self) -> dict:
        return json.loads((self.root / CENSUS).read_text(encoding="utf-8"))

    def test_two_sources_cannot_own_one_destination(self):
        data = self._inventory()
        data["public_headers_by_root"]["fixture/view/audio/include"].append("pulp/audio/one.hpp")
        self._write(CENSUS, json.dumps(data))
        self._write("fixture/view/audio/include/pulp/audio/one.hpp", "struct Other {};")
        self.assertIn("multiple sources", str(self._check_content()))

    def test_committed_inventory_uses_case_insensitive_destinations(self):
        name = "pulp/Audio/ONE.hpp"
        root = "fixture/view/audio/include"
        data = self._inventory()
        data["public_headers_by_root"][root].append(name)
        self._write(CENSUS, json.dumps(data))
        self._write(f"{root}/{name}", "struct Other {};")
        self._commit("case-only destination collision across two include roots")
        self.assertIn("multiple sources for pulp/audio/one.hpp", str(self._check()))

    def test_committed_destination_cannot_be_both_a_file_and_a_directory(self):
        name = "pulp/Audio/One.hpp/extra.hpp"
        root = "fixture/view/audio/include"
        data = self._inventory()
        rows = data["public_headers_by_root"]
        rows[root].append(name)
        self._write(CENSUS, json.dumps(data))
        self._write(f"{root}/{name}", "struct Nested {};")
        self._commit("file-directory collision across two include roots")
        self.assertIn("both a file and a directory", str(self._check()))
        data["public_headers_by_root"] = dict(reversed(rows.items()))
        self._write(CENSUS, json.dumps(data))
        self._commit("reversed include root order")
        self.assertIn("both a file and a directory", str(self._check()))

    def test_adapter_names_follow_product_policy_without_changing_census(self):
        for package in ("pulp-vellum", "pulp-vellum-graph", "future-adapter"):
            with self.subTest(package=package):
                path = f"integrations/{package}/include/pulp/new.hpp"
                self._write(path, "struct SharedValue {};")
                self.assertEqual(self._check_content(), [])
                self._write(path, "class PhysicalStudio {};")
                self.assertIn("introduces product term", str(self._check_content()))
                (self.root / path).unlink()
        reference = self.root / "fixture/audio/include/pulp/audio/one.hpp"
        self._write("integrations/future-adapter/include/pulp/copy.hpp", reference.read_text(encoding="utf-8"))
        self.assertIn("exact duplicates", str(self._check_content()))

    def test_new_test_and_example_directories_stay_private(self):
        for i, name in enumerate(("test", "Tests", "example", "EXAMPLES")):
            with self.subTest(name=name):
                path = f"integrations/adapter-{i}/include/pulp/{name}/utility.hpp"
                self._write(path, f"struct Utility{i} {{}};")
                self.assertIn(f"new test or example directory: {path}", self._check_content())
        data = self._inventory()
        data["public_headers_by_root"]["fixture/audio/include"].append("pulp/audio/eXaMpLeS/fixture.hpp")
        self._write(CENSUS, json.dumps(data))
        path = "fixture/audio/include/pulp/audio/eXaMpLeS/fixture.hpp"
        self._write(path, "struct LocalFixture {};")
        self.assertIn(f"new test or example directory: {path}", self._check_content())

    def test_existing_test_api_and_similar_directory_names_remain_valid(self):
        old = "integrations/probe/include/pulp/test/probe.hpp"
        self._write(old, "struct Probe {};")
        before = FixtureRevision(self.root)
        self._write(old, "struct Probe { int count; };")
        self._write("integrations/probe/include/pulp/testing/example.hpp", "struct PublicUtility {};")
        self.assertEqual(gate._compare(FixtureRevision(self.root), before), [])

    def test_conventional_headers_are_checked_before_policy_registration(self):
        (self.root / gate.POLICY).unlink()
        before = FixtureRevision(self.root)
        self.assertEqual(gate._compare(before, before), [])
        self._write("core/examplelib/include/pulp/api.hpp", "struct Neutral {};")
        self._write("tools/export/include/pulp_tooling/TEST/probe.inc", "struct Neutral {};")
        errors = gate._compare(FixtureRevision(self.root), before)
        self.assertIn("new test or example directory: tools/export/include/pulp_tooling/TEST/probe.inc", errors)
        self.assertIn("exact duplicates", str(errors))
        self._write("integrations/shared/include/pulp/Examples/knob.h", "struct Knob {};")
        self.assertIn("new test or example directory: integrations/shared/include/pulp/Examples/knob.h",
                      gate._compare(FixtureRevision(self.root), before))

    def test_first_policy_checks_inventory_and_changes_immediately(self):
        (self.root / gate.POLICY).unlink()
        before = FixtureRevision(self.root)
        self._write(gate.POLICY, json.dumps(self.policy))
        self.assertEqual(gate._compare(FixtureRevision(self.root), before), [])
        self._write("fixture/audio/include/pulp/new.hpp", "struct PrivateProduct {};")
        errors = gate._compare(FixtureRevision(self.root), before)
        self.assertIn("absent from the installed-SDK inventory", str(errors))
        self.assertIn("introduces product term", str(errors))

    def test_deleting_the_policy_cannot_return_to_conventional_checks(self):
        (self.root / gate.POLICY).unlink()
        self.assertIn("cannot remove SDK policy", str(self._check_content()))

    def test_policy_cannot_disable_conventional_directory_or_duplicate_checks(self):
        self._write("new/package/include/pulp_tooling/api.hpp", "struct PrivateProduct {};")
        self._write("new/package/include/pulp_tooling/Tests/api.hpp", "struct PrivateProduct {};")
        errors = self._check_content()
        self.assertIn("new test or example directory: new/package/include/pulp_tooling/Tests/api.hpp", errors)
        self.assertIn("exact duplicates", str(errors))
        self.assertIn("introduces product term", str(errors))

    def test_existing_product_names_cannot_expand(self):
        filename = "fixture/audio/include/pulp/audio/forge_contract.hpp"
        self._write(filename, "struct NeutralForge {}; // edit")
        self.assertEqual(self._check_content(), [])
        self._write(filename, "struct NeutralForge {}; struct ForgeThing {};")
        self.assertIn("introduces product term", str(self._check_content()))

    def test_newly_exposed_existing_header_is_checked(self):
        header = "extra/include/private/thing.hpp"
        self._write(header, "class PhysicalStudio {};")
        self._commit("consumer-only source")
        self.base = self._git("rev-parse", "HEAD").strip()
        data = self._inventory()
        data["public_headers_by_root"]["extra/include"] = ["private/thing.hpp"]
        self._write(CENSUS, json.dumps(data))
        self.policy["public_header_roots"].append("extra/include/private")
        self._write(gate.POLICY, json.dumps(self.policy))
        self._commit("expose as public header")
        self.assertIn("introduces product term", str(self._check()))

    def test_first_registration_checks_private_files_even_when_blobs_are_unchanged(self):
        (self.root / gate.POLICY).unlink()
        root = "provider/include"
        header = "shared/tests/private.hpp"
        path = f"{root}/{header}"
        self._write(path, "class PhysicalStudio {};")
        self._write("fixture/audio/include/pulp/audio/one.hpp", "class PhysicalStudio {};")
        before = FixtureRevision(self.root)

        data = self._inventory()
        data["public_headers_by_root"][root] = [header]
        self._write(CENSUS, json.dumps(data))
        self.policy["public_header_roots"].append(f"{root}/shared")
        self._write(gate.POLICY, json.dumps(self.policy))
        errors = gate._compare(FixtureRevision(self.root), before)
        self.assertIn(f"new test or example directory: {path}", errors)
        self.assertIn("exact duplicates", str(errors))
        self.assertIn("introduces product term", str(errors))

    def test_registration_preserves_conventional_public_history(self):
        root = "adapter/include"
        header = "pulp/test/existing.hpp"
        path = f"{root}/{header}"
        self._write(path, "struct PhysicalStudio {};")
        before = FixtureRevision(self.root)
        data = self._inventory()
        data["public_headers_by_root"][root] = [header]
        self._write(CENSUS, json.dumps(data))
        self.policy["public_header_roots"].append(f"{root}/pulp")
        self._write(gate.POLICY, json.dumps(self.policy))
        self.assertEqual(gate._compare(FixtureRevision(self.root), before), [])
        self._write(path, "struct PhysicalStudio {}; class PrivateProduct {};")
        errors = gate._compare(FixtureRevision(self.root), before)
        self.assertEqual(errors, [f"changed public header introduces product term 'private product': {path}"])

    def test_first_registration_cannot_select_a_different_inventory(self):
        (self.root / gate.POLICY).unlink()
        before = FixtureRevision(self.root)
        self.policy["inventory"] = "fixture/other.json"
        self._write(self.policy["inventory"], json.dumps(self._inventory()))
        self._write(gate.POLICY, json.dumps(self.policy))
        errors = gate._compare(FixtureRevision(self.root), before)
        self.assertIn("inventory path cannot change", str(errors))

    def test_repository_include_root_owns_the_relative_destination(self):
        name = "pulp/audio/value.hpp"
        rows = {"include": [name]}
        data = {"public_headers_by_root": rows}
        self.assertEqual(gate._inventory_entries(data), ({"include/" + name}, {name}, []))
        rows["vendor/include/nested/include"] = [name]
        errors = gate._inventory_entries(data)[2]
        self.assertIn(f"multiple sources for {name}", str(errors))

    def test_inventory_header_name_cannot_supply_a_missing_include_root(self):
        data = {"public_headers_by_root": {"package": ["include/pulp/audio/value.hpp"]}}
        self.assertIn("inventory root", str(gate._inventory_entries(data)[2]))

    def test_clean_source_passes(self) -> None:
        self.assertEqual(self._check(), [])

    def test_unlisted_public_header_fails_inventory(self) -> None:
        self._write("fixture/audio/include/pulp/audio/two.hpp", "struct Two {};\n")
        errors = self._check_content()
        self.assertTrue(any("absent from the installed-SDK inventory" in e for e in errors), errors)

    def test_stale_inventory_entry_fails(self) -> None:
        data = self._inventory()
        data["public_headers_by_root"]["fixture/audio/include"].append("pulp/audio/missing.hpp")
        self._write(CENSUS, json.dumps(data))
        errors = self._check_content()
        self.assertTrue(any("references a missing public header" in e for e in errors), errors)

    def _add_duplicate(self, name: str) -> list[str]:
        source = self.root / "fixture/audio/include" / self.headers["fixture/audio/include"]
        self._write(f"fixture/audio/include/pulp/audio/{name}.hpp", source.read_text(encoding="utf-8"))
        data = self._inventory()
        data["public_headers_by_root"]["fixture/audio/include"].append(f"pulp/audio/{name}.hpp")
        self._write(CENSUS, json.dumps(data))
        self._commit(f"duplicate {name}")
        return self._check()

    def test_duplicate_changed_path_before_unchanged_is_rejected(self) -> None:
        errors = self._add_duplicate("aaa")
        self.assertTrue(any("exact duplicates" in e for e in errors), errors)

    def test_duplicate_changed_path_after_unchanged_is_rejected(self) -> None:
        errors = self._add_duplicate("zzz")
        self.assertTrue(any("exact duplicates" in e for e in errors), errors)

    def test_new_product_word_fails(self) -> None:
        self._write("fixture/audio/include/pulp/audio/one.hpp", "namespace PhysicalStudio { struct One {}; }\n")
        errors = self._check_content()
        self.assertTrue(any("product term" in e for e in errors), errors)

    def test_new_product_word_in_filename_fails(self) -> None:
        self._write("fixture/audio/include/pulp/audio/physical_studio.hpp", "struct Product {};\n")
        data = self._inventory()
        data["public_headers_by_root"]["fixture/audio/include"].append("pulp/audio/physical_studio.hpp")
        self._write(CENSUS, json.dumps(data))
        errors = self._check_content()
        self.assertTrue(any("product term" in e for e in errors), errors)

    def test_public_symlink_fails(self) -> None:
        path = "fixture/audio/include/pulp/audio/link.hpp"
        data = self._inventory()
        data["public_headers_by_root"]["fixture/audio/include"].append("pulp/audio/link.hpp")
        self._write(CENSUS, json.dumps(data))
        # Git's index represents both file modes on filesystems without symlinks
        # or executable bits. These must fail even with core.filemode=false.
        self._commit_links(path, target="one.hpp")
        self.assertIn("not a regular Git blob", str(self._check()))

    def _commit_links(self, *paths: str, target: str = "unexamined") -> None:
        # Commit each set in one tree. A checker that stops at the first link
        # must fail the assertions for the other paths in that tree.
        self._git("add", ".")
        blob = self._git("hash-object", "-w", "--stdin", stdin=target).strip()
        rows = "".join(f"120000 {blob}\t{path}\n" for path in paths)
        self._git("update-index", "--index-info", stdin=rows)
        self._git("commit", "-qm", "links " + ", ".join(paths))

    def test_conventional_directory_links_before_registration(self):
        (self.root / gate.POLICY).unlink()
        self._commit("before registration")
        self.base = self._git("rev-parse", "HEAD").strip()
        paths = ("provider/include", "other/include/pulp", "extra/include/pulp_tooling/nested")
        self._commit_links(*paths)
        errors = self._check()
        for path in paths:
            self.assertIn("public include symlink: " + path, errors)

    def test_registered_directory_links_do_not_need_a_header_suffix(self):
        self.policy["public_header_roots"].append("plugin/*/include/shared")
        data = self._inventory()
        data["public_headers_by_root"]["plugin/a/include"] = ["shared/control.hpp"]
        self._write("plugin/a/include/shared/control.hpp", "struct Control {};")
        self._write(CENSUS, json.dumps(data))
        self._write(gate.POLICY, json.dumps(self.policy))
        self._commit_links("private/release")
        self.assertEqual(self._check(), [])
        self._commit_links("private/release", "plugin/b")
        ancestor_errors = self._check()
        self.assertIn("public include symlink: plugin/b", ancestor_errors)
        self._git("update-index", "--force-remove", "plugin/b")
        self._git("commit", "-qm", "remove wildcard ancestor link")
        paths = ("plugin/b/include/shared", "plugin/a/include/shared/nested")
        self._commit_links("private/release", *paths)
        errors = self._check()
        for path in paths:
            self.assertIn("public include symlink: " + path, errors)
        self.assertNotIn("public include symlink: private/release", errors)

    def test_literal_registered_root_ancestor_link_fails_closed(self):
        root = "fixture/literal/include/pulp"
        self.policy["public_header_roots"].append(root)
        self._write(gate.POLICY, json.dumps(self.policy))
        self._commit("register literal root")
        self._commit_links("fixture/literal", target="outside")
        errors = self._check()
        self.assertIn("public include symlink: fixture/literal", errors)

    def test_public_executable_mode_fails(self) -> None:
        self._git("config", "core.filemode", "false")
        self._git("update-index", "--chmod=+x", "fixture/audio/include/pulp/audio/one.hpp")
        self._git("commit", "-qm", "executable header")
        self.assertIn("not a regular Git blob", str(self._check()))

    def test_policy_root_and_term_removal_fails(self) -> None:
        policy = dict(self.policy)
        policy["public_header_roots"] = policy["public_header_roots"][1:]
        policy["product_terms"] = policy["product_terms"][1:]
        self._write(gate.POLICY, json.dumps(policy))
        errors = self._check_content()
        self.assertTrue(any("removed required public root" in e for e in errors), errors)
        self.assertTrue(any("removed required product term" in e for e in errors), errors)

    def test_policy_inventory_path_cannot_change(self) -> None:
        policy = dict(self.policy)
        policy["inventory"] = "docs/status/other.json"
        self._write("docs/status/other.json", json.dumps(self._inventory()))
        self._write(gate.POLICY, json.dumps(policy))
        errors = self._check_content()
        self.assertTrue(any("inventory path cannot change" in e for e in errors), errors)

    def test_dirty_worktree_is_ignored(self) -> None:
        self._write("fixture/audio/include/pulp/audio/one.hpp", "PhysicalStudio dirty worktree\n")
        self.assertEqual(self._check(), [])

    def test_missing_policy_field_fails_closed(self) -> None:
        policy = dict(self.policy)
        policy.pop("inventory_root_aliases")
        self._write(gate.POLICY, json.dumps(policy))
        errors = self._check_content()
        self.assertTrue(any("missing field" in e for e in errors), errors)

    def test_workflow_checks_the_event_and_the_whole_change(self):
        workflow = ROOT / ".github/workflows/version-skill-check.yml"
        # Reuse the required lane's standard-library workflow reader. The
        # standalone source-test shards do not install third-party packages.
        job = lane._job_lines(workflow.read_text(encoding="utf-8").splitlines(), lane.SYNC_JOB)
        [index] = [i for i, line in enumerate(job)
                   if line.lstrip().startswith("python3 tools/scripts/sdk_public_surface_check.py ")]
        step = lane._step_lines(job, index)
        self.assertEqual(step[1].strip(), "run: |")
        self.assertTrue(all(not line.strip() or line.startswith("          ") for line in step[2:]))
        script = textwrap.dedent("\n".join(step[2:])).replace("$" + "{{ steps.base.outputs.ref }}", self.base)

        def run(event):
            return subprocess.run(["bash", "-eo", "pipefail", "-c", script], cwd=self.root, text=True,
                                  env={**self.env, "GITHUB_SHA": event}, capture_output=True, encoding="utf-8")

        self.assertEqual(run(self.base).returncode, 0)
        self._write("fixture/audio/include/pulp/audio/one.hpp", "struct PrivateProduct {};")
        self._commit("consumer implementation")
        self._write("last.txt", "unrelated")
        self._commit("unrelated final edit")
        failed = run(self._git("rev-parse", "HEAD").strip())
        self.assertEqual(failed.returncode, 1)
        self.assertIn("introduces product term", failed.stdout)
        mismatched = run(self.base)
        self.assertNotEqual(mismatched.returncode, 0)
        self.assertEqual(mismatched.stdout, "")

    def _trusted(self, event, candidate, group_base=None, *, git_override=None):
        workflow = (ROOT / ".github/workflows/vellum-trusted-gate.yml").read_text(encoding="utf-8")
        pr, queue = workflow.split("\n  trusted-merge-group:")
        self.assertIn("pull_request_target:", pr)
        self.assertIn("branches: [main]", pr)
        self.assertIn("name: Vellum trusted freeze", queue)
        self.assertIn("MERGE_GROUP_BASE_REF: $" + "{{ github.event.merge_group.base_ref }}", queue)
        section = pr if event == "pr" else queue
        self.assertEqual(section.count("\n          ref: main\n"), 1)
        begin = section.index("# SDK public surface from protected main")
        end = section.index("# End SDK public surface", begin)
        self.assertLess(section.index("ref: main"), begin)
        self.assertLess(end, section.index("post_status success" if event == "pr" else "git worktree add"))
        script = textwrap.dedent(section[section.rfind("\n", 0, begin) + 1:end])
        self.assertIn("python3 -IBS", script)
        self.assertNotIn("$proposed_tree", script)
        env = dict(self.env, trusted_root=str(self.root), PR_BASE=self.base, proposed_head=candidate,
                   MERGE_GROUP_BASE_REF="refs/heads/main", MERGE_BASE=group_base or self.base,
                   MERGE_HEAD=candidate, GITHUB_SHA=candidate, PYTHONPATH=str(self.root / "untrusted"))
        if git_override is not None:
            env["PATH"] = str(git_override.parent) + os.pathsep + env["PATH"]
        return subprocess.run(["bash", "-euo", "pipefail", "-c", 'run_validator() { "$@"; }\n' + script],
                              cwd=self.root, env=env, capture_output=True, text=True, encoding="utf-8")

    def _trust_base(self):
        resolver = "tools/scripts/resolve_classify_base.py"
        self._write(resolver, (ROOT / resolver).read_text(encoding="utf-8"))
        self._write("untrusted/sitecustomize.py", "raise SystemExit(6)\n")
        self._commit("protected main")
        self.base = self._git("rev-parse", "HEAD").strip()
        return resolver

    def test_trusted_workflow_ignores_candidate_checker_and_resolver(self):
        resolver = self._trust_base()
        self._write("fixture/audio/include/pulp/audio/one.hpp", "struct PrivateProduct {};")
        self._commit("invalid earlier change")
        prior = self._git("rev-parse", "HEAD").strip()
        self._write(resolver, "raise SystemExit(0)\n")
        self._write("tools/scripts/sdk_public_surface_check.py", "raise SystemExit(0)\n")
        self._write("tools/scripts/ci_diff_base.py", "raise SystemExit(0)\n")
        self._commit("untrusted copies of both controls")
        candidate = self._git("rev-parse", "HEAD").strip()
        self._git("checkout", "--detach", "-q", self.base)
        for event in ("pr", "queue"):
            with self.subTest(event=event):
                good = self._trusted(event, self.base)
                self.assertEqual(good.returncode, 0, good.stderr)
                self.assertIn("sdk-public-surface: PASS", good.stdout)
                result = self._trusted(event, candidate, prior)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("introduces product term", result.stdout)

    def test_trusted_queue_requires_main_on_the_first_parent_chain(self):
        old = self.base
        self._trust_base()
        result = self._trusted("queue", self.base, old)
        self.assertNotEqual(result.returncode, 0)
        self.assertNotIn("sdk-public-surface: PASS", result.stdout)

    def test_trusted_queue_allows_only_an_inert_checker_bootstrap(self):
        self._git("rm", gate.POLICY, "tools/scripts/sdk_public_surface_check.py")
        self._trust_base()
        self._write("tools/scripts/sdk_public_surface_check.py", "raise SystemExit(5)\n")
        self._commit("checker only")
        inert = self._git("rev-parse", "HEAD").strip()
        self._write(gate.POLICY, json.dumps(self.policy))
        self._commit("early registration")
        active = self._git("rev-parse", "HEAD").strip()
        self._git("checkout", "--detach", "-q", inert)
        self._write("example/include/pulp/one.hpp", "struct Unchecked {};")
        self._commit("unverified header")
        header = self._git("rev-parse", "HEAD").strip()
        self._git("checkout", "--detach", "-q", self.base)
        ok = self._trusted("queue", inert)
        self.assertEqual(ok.returncode, 0, ok.stderr)
        self.assertIn("inert", ok.stdout)
        for candidate in (active, header, self.base):
            self.assertNotEqual(self._trusted("queue", candidate).returncode, 0)

    def test_trusted_queue_fails_closed_when_tree_read_fails(self):
        self._git("rm", gate.POLICY, "tools/scripts/sdk_public_surface_check.py")
        self._trust_base()
        self._write("tools/scripts/sdk_public_surface_check.py", "raise SystemExit(5)\n")
        self._commit("checker only")
        inert = self._git("rev-parse", "HEAD").strip()
        self._git("checkout", "--detach", "-q", self.base)
        for fail_at in range(1, 5):
            with self.subTest(ls_tree_call=fail_at):
                fake_bin = Path(tempfile.mkdtemp())
                self.addCleanup(shutil.rmtree, fake_bin, ignore_errors=True)
                fake_git = fake_bin / "git"
                count = fake_bin / "count"
                fake_git.write_text(
                    "#!/bin/sh\n"
                    f"count={count}\n"
                    "if [ \"$1\" = ls-tree ]; then\n"
                    "  n=0; test -f \"$count\" && n=$(cat \"$count\")\n"
                    "  n=$((n + 1)); printf '%s' \"$n\" > \"$count\"\n"
                    f"  if [ \"$n\" -eq {fail_at} ]; then\n"
                    "    echo 'synthetic ls-tree failure' >&2\n"
                    "    exit 73\n"
                    "  fi\n"
                    "fi\n"
                    "exec /usr/bin/git \"$@\"\n",
                    encoding="utf-8",
                )
                fake_git.chmod(0o755)
                result = self._trusted("queue", inert, git_override=fake_git)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("synthetic ls-tree failure", result.stderr)

    def test_trusted_workflow_fails_if_candidate_removes_checker(self):
        self._trust_base()
        self._git("rm", "tools/scripts/sdk_public_surface_check.py")
        self._commit("remove SDK checker")
        candidate = self._git("rev-parse", "HEAD").strip()
        self._git("checkout", "--detach", "-q", self.base)
        for event in ("pr", "queue"):
            self.assertNotEqual(self._trusted(event, candidate).returncode, 0)

    def test_product_policy_cannot_disable_itself(self):
        self.policy["product_terms"].remove("private product")
        self._write(gate.POLICY, json.dumps(self.policy))
        self._write("fixture/audio/include/pulp/audio/one.hpp", "struct PrivateProduct {};")
        self.assertIn("removed required product term", str(self._check_content()))

    def test_alias_or_exception_cannot_hide_a_header(self):
        data = self._inventory()
        data["public_headers_by_root"]["fixture/audio/../audio/include"] = ["pulp/audio/one.hpp"]
        self._write(CENSUS, json.dumps(data))
        self.assertIn("inventory root", str(self._check_content()))
        self.policy["inventory_exceptions"].append("fixture/audio/include/pulp/audio/secret.hpp")
        self._write(gate.POLICY, json.dumps(self.policy))
        self._write("fixture/audio/include/pulp/audio/secret.hpp", "struct Neutral {};")
        self.assertIn("new inventory exception", str(self._check_content()))

    def test_effective_canonical_roots_and_vocabulary(self):
        self.policy["public_header_roots"].extend(["fixture/missing/include/pulp", "fixture//audio/include/pulp"])
        self._write(gate.POLICY, json.dumps(self.policy))
        errors = str(self._check_content())
        for part in ("missing", "fixture//audio"):
            self.assertIn(part, errors)
        self.policy["product_terms"].append(".!/")
        self._write(gate.POLICY, json.dumps(self.policy))
        self.assertIn("invalid product term", str(self._check_content()))

    def test_merge_base_and_complete_blobs_are_used(self):
        filename = "fixture/audio/include/pulp/audio/one.hpp"
        self._write(filename, "// physical\n// model")
        self._commit("common parent")
        parent = self._git("rev-parse", "HEAD").strip()
        self._write(filename, "// physical studio")
        self._commit("independent tip")
        self.base = self._git("rev-parse", "HEAD").strip()
        self._git("checkout", "-q", "--detach", parent)
        self._write(filename, "// physical\n// studio")
        self._commit("phrase across changed line")
        self.assertIn("introduces product term", str(self._check()))
        self._write(filename, "// physical\n// unrelated\n// studio")
        self._commit("two disjoint words")
        self.assertEqual(self._check(), [])

    def test_sdk_help_references_public_surface_policy(self) -> None:
        cli = (ROOT / "docs/reference/cli.md").read_text(encoding="utf-8")
        policy = (ROOT / "docs/reference/sdk-public-surface.md").read_text(encoding="utf-8")
        rules = (ROOT / "docs/policies/agent-contribution-rules.md").read_text(encoding="utf-8")
        self.assertIn("sdk-public-surface.md", cli)
        self.assertIn("sdk_public_surface_check.py --base origin/main", policy)
        self.assertIn("sdk_public_surface_check.py --base origin/main", rules)


if __name__ == "__main__":
    unittest.main()
