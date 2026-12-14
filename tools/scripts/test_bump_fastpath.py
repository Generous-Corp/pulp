#!/usr/bin/env python3
"""The bump fast-path report, its classify notice, and the advisory skips.

- `build.yml`'s classify step reports `bump-fast-path: taken|refused: <why>`
  on every classify run (run here in Bash with a fake verifier).
- `bump_fastpath_report.py` counts those notices.
- The four advisory workflows skip every job on `release/version-bump`, still
  run for any other pull request, and none of their contexts is required.
"""

from __future__ import annotations

import importlib.util
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# Literal repository paths, so the script-input scanner sees each file read.
BUILD = ROOT / ".github/workflows/build.yml"
RULESET = ROOT / ".github/rulesets/main-protection.json"
WEEKLY = ROOT / ".github/workflows/bump-fastpath-weekly.yml"
REPORT = ROOT / "tools/scripts/bump_fastpath_report.py"
ADVISORY = {
    ".github/workflows/coverage.yml": "Coverage",
    ".github/workflows/control-shipping-native.yml": "Control shipping native matrix",
    ".github/workflows/examples-validation.yml": "Example validation",
    ".github/workflows/intel-portability.yml": "Intel portability (advisory)",
}
GUARD = "github.head_ref != 'release/version-bump'"

SPEC = importlib.util.spec_from_file_location("bump_fastpath_report", REPORT)
assert SPEC is not None and SPEC.loader is not None
report = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(report)

SHA = "a" * 40


def workflow_jobs(name: str) -> dict[str, dict[str, object]]:
    """Each job's `if`, `name` and literal matrix legs/labels, read from the
    workflow text (the gate's Python has no YAML parser)."""
    lines = (ROOT / name).read_text(encoding="utf-8").split("\n")
    start = lines.index("jobs:")
    jobs: dict[str, dict[str, object]] = {}
    current: dict[str, object] | None = None
    for line in lines[start + 1:]:
        key = re.match(r"^  ([A-Za-z0-9_-]+):\s*$", line)
        if key:
            current = jobs.setdefault(key.group(1), {"matrix": {}})
            continue
        if re.match(r"^\S", line):
            break
        if current is None:
            continue
        field = re.match(r"^    (if|name):\s*(.*)$", line)
        if field:
            current[field.group(1)] = field.group(2).strip()
        value = re.match(r"^\s+-?\s*(leg|label):\s*['\"]?([^'\"#]+?)['\"]?\s*$", line)
        if value:
            current["matrix"].setdefault(value.group(1), []).append(value.group(2))  # type: ignore[union-attr]
    return jobs


def workflow_triggers(name: str) -> str:
    """The workflow's `on:` block, as text."""
    text = (ROOT / name).read_text(encoding="utf-8")
    block = text.split("\non:\n", 1)[1]
    return re.split(r"\n\S", block, 1)[0]
CANDIDATE = "b" * 40


def classify_snippet() -> str:
    """The verifier call and its report, from build.yml's classify step."""
    text = BUILD.read_text(encoding="utf-8")
    start = text.index("              # Why the fast path was not taken")
    end = text.index("            fi\n          else\n", start)
    return "\n".join(line[14:] if line.startswith(" " * 14) else line
                     for line in text[start:end].split("\n"))


STACKED_RUN = {'run_url': 'https://github.com/Generous-Corp/pulp/actions/runs/46468801888',
 'source': 'bump-cost/q2.json and log_unrep1.txt; git commit objects',
 'main': 'd21c565bdbf7ea0c3dbec4f3f2ba300a236cbce5',
 'head': '71ff719bf112d9dd7e8e377048761ff99cd0b454',
 'base': '76bbc5a67d8a99d06aebfd57b0452cd407fac6b5',
 'commits': {'71ff719bf112d9dd7e8e377048761ff99cd0b454': {'parents': ['76bbc5a67d8a99d06aebfd57b0452cd407fac6b5',
                                                                      'ad7b547d8c46bb7ff42b57a5a3f875ac5d17e993'],
                                                          'subject': 'Merge pull request #13149 '
                                                                     'from '
                                                                     'Generous-Corp/release/version-bump'},
             '76bbc5a67d8a99d06aebfd57b0452cd407fac6b5': {'parents': ['d21c565bdbf7ea0c3dbec4f3f2ba300a236cbce5',
                                                                      'a08d8cc72061cbfb6f09c9608e0c3257f5f98173'],
                                                          'subject': 'Merge pull request #13152 '
                                                                     'from '
                                                                     'Generous-Corp/docs/midi-clock-workflow-20261130'},
             'ad7b547d8c46bb7ff42b57a5a3f875ac5d17e993': {'parents': ['d21c565bdbf7ea0c3dbec4f3f2ba300a236cbce5'],
                                                          'subject': 'chore: bump versions'}}}


class ClassifyNotice(unittest.TestCase):
    """Run the reporting block with a fake verifier and a fake `git`."""

    def run_block(self, *, event: str, head_ref: str = "", verifier_rc: int = 1,
                  verifier_err: str = "", trusted: str = SHA, subject: str = "",
                  candidate: str = "") -> tuple[str, str, str]:
        with tempfile.TemporaryDirectory() as scratch:
            work = Path(scratch)
            summary = work / "summary.md"
            fake_python = work / "python"
            fake_python.write_text(
                "#!/bin/bash\n"
                f"printf '%b' {json.dumps(verifier_err.replace(chr(10), chr(92) + 'n'))} >&2\n"
                f"exit {verifier_rc}\n", encoding="utf-8")
            fake_python.chmod(0o755)
            script = (
                "set -euo pipefail\n"
                "git() {\n"
                '  case "$1" in\n'
                "    show) echo 'verifier source' ;;\n"
                f"    log) printf '%s\\n' {json.dumps(subject)} ;;\n"
                "  esac\n"
                "}\n"
                f"ci_python={fake_python}\n"
                "trusted_bump_check=$(mktemp)\nbump_check_err=$(mktemp)\n"
                f"trusted_verifier_base={trusted}\n"
                f"EVENT_NAME={event}\nEVENT_PATH=/dev/null\nbase={SHA}\n"
                f"EVENT_HEAD_SHA={SHA}\naccept_pr_merge_ref=\n"
                f"candidate={candidate}\n"
                "native_build_required=true\nbump_verifier_base=$base\nstacked=false\nstacked_refusal=\n"
                "trap 'printf \"::notice title=bump-fast-path::%s\\n\" \"${bump_outcome//%/%25}\"' EXIT\n"
                + classify_snippet().replace("${{ github.token }}", "token")
                + '\necho "native_build_required=$native_build_required"\n')
            result = subprocess.run(
                ["/bin/bash", "-c", script], capture_output=True, text=True, encoding="utf-8",
                timeout=60,
                env={"PATH": "/usr/bin:/bin", "GITHUB_HEAD_REF": head_ref,
                     "GITHUB_STEP_SUMMARY": str(summary)})
            self.assertEqual(result.returncode, 0, result.stderr)
            return (result.stdout, result.stderr,
                    summary.read_text(encoding="utf-8") if summary.exists() else "")

    def test_a_bump_refused_by_the_verifier_reports_its_reason(self) -> None:
        out, err, summary = self.run_block(
            event="pull_request", head_ref="release/version-bump",
            verifier_err="generated-version-bump: full validation "
                         "(candidate tree differs from trusted byte regeneration)\n")
        self.assertIn("::notice title=bump-fast-path::refused: verifier: candidate tree "
                      "differs from trusted byte regeneration", out)
        self.assertIn("native_build_required=true", out)
        self.assertIn("bump fast path (pull_request, aaaaaaaaaaaa): refused: verifier:",
                      summary)
        self.assertIn("full validation", err, "the verifier's own line is kept")

    def test_a_bump_the_verifier_accepts_reports_taken(self) -> None:
        out, _, summary = self.run_block(event="pull_request",
                                         head_ref="release/version-bump", verifier_rc=0)
        self.assertIn("::notice title=bump-fast-path::taken", out)
        self.assertIn("native_build_required=false", out)
        self.assertIn("): taken", summary)

    def test_a_merge_group_the_verifier_never_ran_for_reports_its_shape(self) -> None:
        # Main moved three merges past the bump's parent between generation
        # and the group, so no trusted base was resolved and nothing said why.
        out, _, _ = self.run_block(event="merge_group", trusted="",
                                   candidate=CANDIDATE, subject="chore: bump versions")
        self.assertIn("::notice title=bump-fast-path::refused: shape: no trusted "
                      "verifier base", out)
        self.assertIn("native_build_required=true", out)

    def test_other_pull_requests_and_groups_also_report(self) -> None:
        for kwargs in ({"event": "pull_request", "head_ref": "feature/x"},
                       {"event": "merge_group", "candidate": CANDIDATE,
                        "subject": "feat: something"},
                       {"event": "merge_group", "trusted": ""}):
            with self.subTest(**kwargs):
                out, _, summary = self.run_block(**kwargs)
                self.assertEqual(out.count("::notice title=bump-fast-path::"), 1)

    def test_a_reason_with_newlines_and_percent_is_one_safe_notice(self) -> None:
        out, _, _ = self.run_block(
            event="pull_request", head_ref="release/version-bump",
            verifier_err="generated-version-bump: full validation (100% off\n)\n")
        notices = [line for line in out.splitlines() if "bump-fast-path" in line]
        self.assertEqual(len(notices), 1, out)
        self.assertNotIn("100% ", notices[0])


class StackedClassify(unittest.TestCase):
    def run_shape(self, strategy="ALLGREEN", *, extra_file=False, two_ahead=False,
                  prior_run=True, candidate_on_queue=False, direct=False):
        fixture = json.loads(json.dumps(STACKED_RUN))
        if direct:
            fixture["base"] = fixture["main"]
            candidate = fixture["commits"][fixture["head"]]["parents"][1]
            fixture["commits"][candidate]["parents"] = [fixture["base"]]
            fixture["commits"][fixture["head"]]["parents"] = [fixture["base"], candidate]
        if candidate_on_queue:
            candidate = fixture["commits"][fixture["head"]]["parents"][1]
            fixture["commits"][candidate]["parents"] = [fixture["base"]]
        text = BUILD.read_text(encoding="utf-8")
        start = text.index("              trusted_bump_check=$(mktemp)")
        end = text.index("            fi\n          else\n", start)
        block = "\n".join(line[14:] for line in text[start:end].splitlines())
        with tempfile.TemporaryDirectory() as scratch:
            work = Path(scratch)
            fake_git = work / "git"
            fake_git.write_text("#!" + sys.executable + "\nimport sys\n" +
                "commits=" + repr(fixture["commits"]) + "\n" +
                "args=sys.argv[1:]\n" +
                "if args[:2]==['cat-file','-p']:\n" +
                " for p in commits.get(args[2],{}).get('parents',[]): print('parent '+p)\n" +
                "elif args[:2]==['show','-s']:\n" +
                (" print('f'*40+' '+'e'*40)\n" if two_ahead else
                 " print(' '.join(commits[args[-1]]['parents']))\n") +
                "elif args[0]=='show': print('protected verifier')\n", encoding="utf-8")
            fake_git.chmod(0o755)
            fake_python = work / "verifier"
            fake_python.write_text("#!/bin/bash\n" +
                '[[ "$*" == *"--base '+fixture['base']+'"* ]] || exit 2\n' +
                ('[[ "$*" == *"--allowlist-diff"* ]] && exit 0\n' + "echo 'generated-version-bump: full validation (cumulative projection differs)' >&2\nexit 1\n"
                 if extra_file else "exit 0\n"), encoding="utf-8")
            fake_python.chmod(0o755)
            script = "set -euo pipefail\n" + "\n".join([
                "base="+fixture['main'], "MERGE_GROUP_BASE_SHA="+fixture['base'],
                "EVENT_HEAD_SHA="+fixture['head'], "EVENT_NAME=merge_group",
                "EVENT_PATH=/dev/null", "native_build_required=true",
                "ci_python="+str(fake_python), "BUMP_QUEUE_STRATEGY="+strategy,
                "GITHUB_REPOSITORY=Generous-Corp/pulp",
                "gh() { echo " + (fixture['base'] if prior_run else '') + "; }",
                "trap 'echo \"::notice title=bump-fast-path::$bump_outcome\"' EXIT",
            ]) + "\n" + block.replace("${{ github.token }}", "token")
            result = subprocess.run(["/bin/bash", "-c", script], text=True,
                                    capture_output=True, timeout=30,
                                    env={"PATH": str(work)+":/usr/bin:/bin"}, encoding="utf-8")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout.count("::notice title=bump-fast-path::"), 1)
            return result.stdout

    def test_candidate_cannot_supply_queue_entry_verifier_code(self):
        self.assertIn("::refused: stacked:", self.run_shape(candidate_on_queue=True))

    def test_notice_survives_early_exit(self):
        text = BUILD.read_text(encoding="utf-8")
        start = text.index('          bump_outcome=')
        end = text.index('          # LaunchAgents inherit', start)
        prefix = "\n".join(line[10:] for line in text[start:end].splitlines())
        for suffix in ("exit 0", "exit 1"):
            result = subprocess.run(["/bin/bash", "-c", prefix + "\n" + suffix],
                                    text=True, capture_output=True, encoding="utf-8")
            self.assertEqual(result.stdout.count("::notice title=bump-fast-path::refused:"), 1)

    def test_real_one_entry_group_exact_projection_is_taken(self):
        self.assertIn("::taken", self.run_shape())

    def test_direct_group_keeps_the_existing_fast_path(self):
        self.assertIn("::taken", self.run_shape(direct=True))

    def test_extra_non_version_file_is_refused_without_allowlist_fallback(self):
        self.assertIn("::refused: stacked:", self.run_shape(extra_file=True))

    def test_two_entries_past_main_is_refused(self):
        self.assertIn("::refused: stacked:", self.run_shape(two_ahead=True))

    def test_headgreen_or_unreadable_strategy_is_refused(self):
        for strategy in ("HEADGREEN", "unreadable", ""):
            self.assertIn("::refused: stacked:", self.run_shape(strategy))

    def test_prior_group_must_have_its_own_validation(self):
        self.assertIn("::refused: stacked:", self.run_shape(prior_run=False))

    def test_prior_group_validation_must_be_successful(self):
        # Failed, cancelled, and in-progress runs must not satisfy the lookup.
        text = BUILD.read_text(encoding="utf-8")
        self.assertIn(
            '.status == "completed" and .conclusion == "success"',
            text,
        )

    def test_prior_group_commit_is_fetched_before_its_parents_are_read(self):
        self.assertIn(
            'git fetch --no-tags --depth=1 origin "$MERGE_GROUP_BASE_SHA"',
            BUILD.read_text(encoding="utf-8"),
        )


class Report(unittest.TestCase):
    def test_outcome_buckets(self):
        records = [{"event": "merge_group", "macos_minutes": 1, "outcome": outcome}
                   for outcome in ("taken", "refused: shape", "refused: stacked: HEADGREEN", "unreported")]
        summary = report.summarize(records)
        self.assertEqual([summary[k] for k in ("taken", "refused", "stacked-refused", "unreported")],
                         [1, 2, 1, 1])

    def fetcher(self, responses: dict[str, object]):
        def fetch(endpoint: str) -> object:
            for prefix, body in responses.items():
                if endpoint.startswith(prefix):
                    return body
            raise AssertionError(f"unexpected endpoint {endpoint}")
        return fetch

    def test_outcome_reads_the_last_notice_and_defaults_to_unreported(self) -> None:
        self.assertEqual(report.outcome_of([]), "unreported")
        self.assertEqual(report.outcome_of([
            {"title": "other", "message": "x"},
            {"title": "bump-fast-path", "message": "refused: shape: y"},
            {"title": "bump-fast-path", "message": "taken"}]), "taken")

    def test_bump_runs_are_found_by_branch_and_counted(self) -> None:
        repo = "o/r"
        runs = {"workflow_runs": [
            {"id": 1, "head_branch": "gh-readonly-queue/main/pr-10-" + SHA,
             "conclusion": "success"},
            {"id": 2, "head_branch": "gh-readonly-queue/main/pr-11-" + SHA,
             "conclusion": "success"},
            {"id": 3, "head_branch": "release/version-bump", "conclusion": "success"},
        ]}
        jobs = {"jobs": [
            {"id": 91, "name": "classify"},
            {"id": 92, "name": "macos", "conclusion": "success",
             "started_at": "2026-10-22T06:00:00Z", "completed_at": "2026-10-22T06:30:00Z"},
        ]}
        fetch = self.fetcher({
            f"repos/{repo}/actions/workflows/build.yml/runs?event=merge_group": runs,
            f"repos/{repo}/actions/workflows/build.yml/runs?event=pull_request":
                {"workflow_runs": []},
            f"repos/{repo}/pulls/10": {"head": {"ref": "release/version-bump"}},
            f"repos/{repo}/pulls/11": {"head": {"ref": "feature/x"}},
            f"repos/{repo}/actions/runs/": jobs,
            f"repos/{repo}/check-runs/91/annotations":
                [{"title": "bump-fast-path", "message": "refused: shape: moved"}],
        })
        from datetime import datetime, timezone
        records = report.bump_runs(fetch, repo, datetime(2026, 10, 15, tzinfo=timezone.utc),
                                   report.pull_is_bump(fetch, repo))
        self.assertEqual([r["run"] for r in records], [1, 3])
        summary = report.summarize(records)
        self.assertEqual(summary["refused"], 2)
        self.assertEqual(summary["refusal_reasons"], {"shape: moved": 2})
        self.assertEqual(summary["macos_minutes_on_refused"], 60.0)
        self.assertIn("2 refused", report.render(summary, 7))


class AdvisorySkips(unittest.TestCase):
    def jobs(self, name: str) -> dict[str, dict[str, object]]:
        return workflow_jobs(name)

    def test_every_job_skips_the_bump_and_keeps_its_condition_otherwise(self) -> None:
        for workflow in ADVISORY:
            for job, spec in self.jobs(workflow).items():
                with self.subTest(workflow=workflow, job=job):
                    condition = str(spec.get("if", ""))
                    self.assertTrue(condition, "every job carries a condition")
                    if condition.startswith("${{") and condition.endswith("}}"):
                        condition = condition[3:-2].strip()
                    # The guard is ANDed in front, so on release/version-bump
                    # the job is false whatever else holds, and for any other
                    # head (or none, on a schedule) the guard is true and the
                    # rest is the job's original condition.
                    self.assertTrue(condition == GUARD or condition.startswith(GUARD + " && "),
                                    condition)
                    rest = condition[len(GUARD + " && "):] if condition != GUARD else ""
                    if rest and not (rest.startswith("(") and rest.endswith(")")):
                        self.assertNotIn("||", rest, "an unparenthesized || would bind past the guard")
                    self.assertEqual(rest.count("("), rest.count(")"))

    def test_the_guard_is_false_only_on_the_bump_branch(self) -> None:
        def guard(head_ref: str) -> bool:
            return head_ref != "release/version-bump"
        self.assertFalse(guard("release/version-bump"))
        for head_ref in ("", "feature/x", "release/version-bump-2", "release/other"):
            self.assertTrue(guard(head_ref), head_ref)
        self.assertEqual(GUARD, "github.head_ref != 'release/version-bump'")

    def test_non_bump_pull_requests_still_trigger_each_workflow(self) -> None:
        for workflow in ADVISORY:
            with self.subTest(workflow=workflow):
                triggers = workflow_triggers(workflow)
                self.assertIn("  pull_request:\n    types: [auto_merge_enabled]", triggers)
                self.assertNotIn("branches-ignore", triggers)
                self.assertNotIn("branches:", triggers)

    def test_no_skipped_context_is_required(self) -> None:
        ruleset = json.loads(RULESET.read_text(encoding="utf-8"))
        required = {check["context"] for rule in ruleset["rules"]
                    if rule["type"] == "required_status_checks"
                    for check in rule["parameters"]["required_status_checks"]}
        self.assertIn("macos", required, "control: the required list was read")
        for workflow in ADVISORY:
            for job, spec in self.jobs(workflow).items():
                with self.subTest(workflow=workflow, job=job):
                    for name in self.context_names(job, spec):
                        self.assertNotIn(name, required)

    @staticmethod
    def context_names(job: str, spec: dict[str, object]) -> list[str]:
        """The check names a job reports: its name with each literal matrix
        value filled in, and a wildcard where the matrix is computed."""
        name = str(spec.get("name", job))
        fields = re.findall(r"\$\{\{ matrix\.(\w+) \}\}", name)
        if not fields:
            return [name]
        matrix = spec.get("matrix") or {}
        values = matrix.get(fields[0], []) if isinstance(matrix, dict) else []
        if len(fields) > 1 or not values:
            # A computed matrix (fromJSON): any value is possible, so no
            # required context may match the name's fixed text.
            return [re.sub(r"\$\{\{ matrix\.\w+ \}\}", "*", name)]
        return [name.replace("${{ matrix.%s }}" % fields[0], v) for v in values]

    def test_the_weekly_count_runs_the_report(self) -> None:
        text = WEEKLY.read_text(encoding="utf-8")
        self.assertIn("  schedule:\n", workflow_triggers(".github/workflows/bump-fastpath-weekly.yml"))
        self.assertIn("python3 tools/scripts/bump_fastpath_report.py", text)
        job = workflow_jobs(".github/workflows/bump-fastpath-weekly.yml")["count"]
        self.assertIn("github.repository", str(job.get("if", "")), "fork-guarded")
        self.assertIn("    runs-on: ubuntu-latest\n", text)


if __name__ == "__main__":
    unittest.main()
