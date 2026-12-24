#!/usr/bin/env python3
"""Focused unit coverage for skill_sync_check.py."""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import skill_sync_check as ssc


PAGE = """# Reference

Intro: café → bar.

### alpha

Alpha text.

```sh
# beta
```

#### Alpha details

More alpha.

### beta

Beta text.
"""


class SkillSyncCheckTests(unittest.TestCase):

    def check_page_edit(self, base: bytes, edited: bytes | None, **environment: str) -> set[str]:
        """The skills the gate asks for when a commit turns page.md from `base` into `edited`.

        None deletes the page. Each skill claims a different part of it.
        """
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)

            def git(*arguments: str) -> None:
                subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid",
                                "-c", "commit.gpgsign=false", "-c", "core.autocrlf=false", *arguments],
                               cwd=repo, check=True, capture_output=True)

            claims = {"one": "page.md#alpha", "two": "page.md#beta", "lost": "page.md#absent",
                      "whole": "page.md", "other": "other.md#alpha"}
            for skill in claims:
                (repo / ".agents/skills" / skill).mkdir(parents=True)
                (repo / ".agents/skills" / skill / "SKILL.md").write_bytes(b"skill")
            (repo / "versioning.json").write_bytes(json.dumps({
                "skills": {"skills_dir": ".agents/skills", "path_map": "map.json"}}).encode())
            (repo / "map.json").write_bytes(json.dumps({
                "skills": {skill: {"paths": [path]} for skill, path in claims.items()}}).encode())
            page = repo / "page.md"
            page.write_bytes(base)
            git("init", "-q", "-b", "main")
            git("add", "-A")
            git("commit", "-q", "-m", "base")
            git("checkout", "-q", "-b", "topic")
            page.unlink() if edited is None else page.write_bytes(edited)
            git("commit", "-q", "-a", "-m", "edit")
            # The base branch moves on; its own edit to the page is not this branch's.
            git("checkout", "-q", "main")
            page.write_bytes(b"Moved.\n" + base.replace(b"Beta text.", b"Beta moved."))
            git("commit", "-q", "-a", "-m", "main")
            done = subprocess.run(
                [sys.executable, str(Path(ssc.__file__).resolve()), "--base", "main", "--head", "topic",
                 "--config", str(repo / "versioning.json"), "--repo-root", str(repo)],
                cwd=repo, text=True, encoding="utf-8", capture_output=True,
                env={**os.environ, "PYTHONIOENCODING": "utf-8", **environment})
            self.assertEqual(done.returncode, 1, done.stdout + done.stderr)
            return {skill for skill in claims if f"[{skill}] ✗" in done.stdout}

    def test_a_section_pattern_follows_only_its_section(self) -> None:
        # `lost` names a section the page never has, so any edit asks for it.
        without_beta = PAGE[:PAGE.index("### beta")]
        for name, base, edited, asked in (
            ("introduction", PAGE, PAGE.replace("Intro:", "New intro:"), set()),
            ("section", PAGE, PAGE.replace("Beta text.", "New beta."), {"two"}),
            ("subsection", PAGE, PAGE.replace("More alpha.", "New."), {"one"}),
            ("comment in a fence", PAGE, PAGE.replace("```sh\n# beta", "```sh\n# other"), {"one"}),
            ("mapped section removed", PAGE, without_beta, {"two"}),
            ("mapped section added", without_beta, PAGE, {"two"}),
            ("subsection added", PAGE, PAGE + "\n#### More\n\nText.\n", {"two"}),
            ("other section added", PAGE, PAGE.replace("### beta", "### new\n\nText.\n\n### beta"), set()),
            ("heading renamed", PAGE, PAGE.replace("### beta", "### delta"), {"two"}),
            ("page deleted", PAGE, None, {"one", "two"}),
        ):
            with self.subTest(name):
                self.assertEqual(
                    self.check_page_edit(base.encode(), None if edited is None else edited.encode()),
                    asked | {"lost", "whole"})

    def test_a_page_that_cannot_be_read_counts_as_changed_whole(self) -> None:
        whole = {"one", "two", "lost", "whole"}
        # Only the introduction changes, which no section pattern claims.
        edited = PAGE.replace("Intro:", "New intro:").encode()
        with self.subTest("not UTF-8"):
            self.assertEqual(self.check_page_edit(PAGE.encode(), edited + b"\xff\xfe caf\xe9\n"), whole)
        with self.subTest("a diff with no lines"):
            self.assertEqual(self.check_page_edit(PAGE.encode(), edited + b"\0\n"), whole)

    def test_a_failing_git_counts_every_section_as_changed(self) -> None:
        skill_map = ssc.SkillMap(skills={"one": ["page.md#alpha"], "two": ["page.md#beta"], "other": ["x.md#alpha"]})
        failure = subprocess.CalledProcessError(128, ["git"])
        with mock.patch.object(ssc.subprocess, "run", side_effect=failure):
            self.assertEqual(ssc.changed_section_patterns(["page.md"], skill_map, "base", "head"),
                             {"page.md#alpha", "page.md#beta"})

    def test_the_page_is_read_as_utf_8_in_any_locale(self) -> None:
        # As on Windows, where the locale encoding is not UTF-8.
        self.assertEqual(
            self.check_page_edit(PAGE.encode(), PAGE.replace("Beta text.", "New beta.").encode(),
                                 PYTHONUTF8="0", PYTHONCOERCECLOCALE="0", LC_ALL="C"),
            {"two", "lost", "whole"})

    def test_dependabot_bypass_is_only_applied_by_the_gate_helper(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            (repo / ".agents/skills/ci").mkdir(parents=True)
            (repo / "tools/scripts").mkdir(parents=True)
            (repo / "tools/scripts/versioning.json").write_text(json.dumps({
                "skills": {"skills_dir": ".agents/skills", "path_map": "tools/scripts/skill_path_map.json"},
                "trailers": {"skill_update": "Skill-Update"},
            }), encoding="utf-8")
            (repo / "tools/scripts/skill_path_map.json").write_text(json.dumps({
                "skills": {"ci": {"paths": [".github/workflows/**"]}},
            }), encoding="utf-8")
            with mock.patch.object(ssc, "git_diff_names", return_value=[".github/workflows/build.yml"]), \
                 mock.patch.object(ssc, "git_range_trailers", return_value={}), \
                 mock.patch.object(ssc, "dependabot_uses_only_diff", return_value=True), \
                 mock.patch.object(ssc, "repo_root", return_value=repo):
                self.assertEqual(ssc.main(["--config", str(repo / "tools/scripts/versioning.json"), "--repo-root", str(repo)]), 0)

    def test_load_config_resolves_repo_relative_paths_and_trailer_key(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            config = repo / "versioning.json"
            config.write_text(json.dumps({
                "$schema": "ignored",
                "_comment": "ignored",
                "skills": {
                    "skills_dir": ".agents/skills",
                    "path_map": "tools/scripts/skill_path_map.json",
                },
                "generated_globs": ["build/**"],
                "trailers": {"skill_update": "Skill-Gate"},
            }))

            loaded = ssc.load_config(config, repo)

        self.assertEqual(loaded.skills_dir, repo / ".agents" / "skills")
        self.assertEqual(
            loaded.path_map_file,
            repo / "tools" / "scripts" / "skill_path_map.json",
        )
        self.assertEqual(loaded.generated_globs, ["build/**"])
        self.assertEqual(loaded.trailer_skill_update, "Skill-Gate")

    def test_load_skill_map_ignores_metadata_and_empty_entries(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "skill_path_map.json"
            path.write_text(json.dumps({
                "$schema": "ignored",
                "_comment": "ignored",
                "skills": {
                    "ci": {"paths": [".github/workflows/**"]},
                    "empty": {},
                },
            }))

            loaded = ssc.load_skill_map(path)

        self.assertEqual(loaded.skills["ci"], [".github/workflows/**"])
        self.assertEqual(loaded.skills["empty"], [])

    def test_compute_findings_requires_skill_md_not_sidecar_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            skills_dir = repo / ".agents" / "skills"
            changed = [
                "ci/build.yml",
                ".agents/skills/ci/notes.md",
            ]

            findings = ssc.compute_findings(
                changed=changed,
                skill_map=ssc.SkillMap({"ci": ["ci/**"]}),
                skills_dir=skills_dir,
                repo=repo,
                bypasses={},
            )

        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0].touched_paths, ["ci/build.yml"])
        self.assertFalse(findings[0].skill_md_modified)

    def test_render_report_fails_only_in_enforcing_modes(self) -> None:
        finding = ssc.Finding(
            skill="ci",
            touched_paths=["ci/build.yml"],
            skill_md_modified=False,
            bypass_reason=None,
        )

        report_text, report_code = ssc.render_report(
            [finding],
            trailer_key="Skill-Update",
            mode="report",
        )
        hint_text, hint_code = ssc.render_report(
            [finding],
            trailer_key="Skill-Update",
            mode="hint",
        )

        self.assertEqual(report_code, 1)
        self.assertIn("Skill-sync check FAILED", report_text)
        self.assertIn('Skill-Update: skip skill=ci reason="..."', report_text)
        self.assertEqual(hint_code, 0)
        self.assertIn("SKILL.md NOT updated", hint_text)


if __name__ == "__main__":
    unittest.main()
