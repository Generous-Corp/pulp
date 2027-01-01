"""REST response fixture for release spacing tests."""
import json
import os
import subprocess
import unittest.mock


DECLARED_SCRIPT_INPUTS = ("tools/scripts/fixtures/release-spacing.json",)


class ReleaseEvidenceFixture:
    # Field names and nesting match the runs/jobs REST responses. No network writes.
    def setUp(self):
        self.run = dict(id=1, event="push", head_branch="v1.2.0",
                        status="completed", conclusion="failure", run_attempt=1,
                        created_at="2026-12-29T22:27:50Z", updated_at="2026-12-29T23:29:05Z")
        self.job = dict(id=10, name="CLI intel", status="completed",
                        conclusion="failure", run_attempt=1,
                        check_run_url="https://api.github.com/repos/example/project/check-runs/10",
                        steps=[dict(name="Build SDK tarball (Unix)", conclusion="failure")])
        self.runs = [self.run]
        self.releases = [[]]
        self.annotations = [[]]
        self.log = "Vellum: unsupported target platform: mac-x64"
        self.bad = None
        self.jobs = {}
        self.patch = unittest.mock.patch.dict(os.environ, GITHUB_REPOSITORY="example/project")
        self.patch.start()
        self.addCleanup(self.patch.stop)

    def gh(self, repo, *args, **kwargs):
        path = next(a for a in args if a.startswith("repos/"))
        if self.bad and self.bad in path:
            raise subprocess.CalledProcessError(1, args)
        if "sign-and-release.yml" in path:
            data = [dict(workflow_runs=[])]
        elif "/releases?" in path:
            data = self.releases
        elif "/runs?" in path:
            data = [dict(total_count=len(self.runs), workflow_runs=self.runs)]
        elif "/jobs?" in path:
            jobs = self.jobs.get(path.split("/runs/")[1].split("/")[0], [self.job])
            data = [dict(total_count=len(jobs), jobs=jobs)]
        elif "/annotations?" in path:
            data = self.annotations
        elif path.endswith("/logs"):
            if self.jobs:
                job = next(j for jobs in self.jobs.values() for j in jobs
                           if str(j["id"]) == path.split("/")[-2])
                assert job["conclusion"] == "failure", "non-failed jobs have no log fixture"
            return subprocess.CompletedProcess(args, 0, self.log, "")
        else:
            raise AssertionError(path)
        return subprocess.CompletedProcess(args, 0, json.dumps(data), "")


    def old_gh(self, repo, *args, **kwargs):
        self.calls.append(args)
        if "--allow-escape-sequences" in args:
            return subprocess.CompletedProcess(args, 1, "", "unknown flag: --allow-escape-sequences")
        return self.gh(repo, *args, **kwargs)

    def reconcile_read(self, args):
        data = json.loads(self.gh(None, *args).stdout)
        return data if "--slurp" in args else data[0]
