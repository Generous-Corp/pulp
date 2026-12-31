#!/usr/bin/env python3
"""Planted controls for bounded GPU provenance ancestry hydration."""

from __future__ import annotations

import contextlib
import io
import os
import pathlib
import shlex
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

import hydrate_gpu_provenance_commits as hydration


@contextlib.contextmanager
def fake_git(run):
    with (
        mock.patch.object(hydration.subprocess, "run", side_effect=run),
        mock.patch.object(hydration, "run_fetch", side_effect=run),
    ):
        yield


class HydrationTests(unittest.TestCase):
    def test_checked_in_provenance_fits_the_bounded_commit_budget(self) -> None:
        revisions = hydration.required_commits(pathlib.Path(__file__).resolve().parents[2])
        self.assertGreater(len(revisions), 0)
        self.assertLessEqual(len(revisions), hydration.MAX_COMMITS)

    def test_provenance_at_the_bounded_commit_budget_is_accepted(self) -> None:
        handoff = {
            "entries": [
                {
                    "pulp_paths": [
                        {
                            "repo": "Generous-Corp/pulp",
                            "revision": f"{index:040x}",
                        }
                        for index in range(hydration.MAX_COMMITS - 1)
                    ]
                }
            ]
        }
        receipt = {"verification_equivalent_head": "f" * 40}
        with mock.patch.object(hydration, "load_object", side_effect=[handoff, receipt]):
            self.assertEqual(
                len(hydration.required_commits(pathlib.Path("/repo"))),
                hydration.MAX_COMMITS,
            )

    def test_provenance_over_the_bounded_commit_budget_fails_closed(self) -> None:
        handoff = {
            "entries": [
                {
                    "pulp_paths": [
                        {
                            "repo": "Generous-Corp/pulp",
                            "revision": f"{index:040x}",
                        }
                        for index in range(hydration.MAX_COMMITS + 1)
                    ]
                }
            ]
        }
        receipt = {"verification_equivalent_head": "0" * 40}
        with mock.patch.object(hydration, "load_object", side_effect=[handoff, receipt]):
            with self.assertRaisesRegex(hydration.HydrationError, "allowed range"):
                hydration.required_commits(pathlib.Path("/repo"))

    def test_shallow_boundary_is_reconnected_even_when_objects_exist(self) -> None:
        revision = "a" * 40
        calls: list[list[str]] = []

        def run(command: list[str], **_kwargs: object) -> subprocess.CompletedProcess[str]:
            calls.append(command)
            if command[:3] == ["git", "rev-parse", "--is-shallow-repository"]:
                return subprocess.CompletedProcess(command, 0, "true\n", "")
            return subprocess.CompletedProcess(command, 0, "", "")

        with (
            mock.patch.object(hydration, "required_commits", return_value=[revision]),
            mock.patch.object(hydration, "is_commit", return_value=True),
            fake_git(run),
            mock.patch.dict(os.environ, {"GITHUB_REF": "refs/pull/7882/merge"}),
        ):
            self.assertEqual(hydration.hydrate(pathlib.Path("/repo"), "origin"), (1, 0))

        fetches = [command for command in calls if command[:2] == ["git", "fetch"]]
        self.assertEqual(len(fetches), 1)
        self.assertIn("--unshallow", fetches[0])
        self.assertIn(
            "+refs/pull/7882/merge:refs/pulp-ci/gpu-provenance/event", fetches[0]
        )

    def test_absent_merge_ref_falls_back_to_the_pull_request_head(self) -> None:
        revision = "a" * 40
        calls: list[list[str]] = []

        def run(command: list[str], **_kwargs: object) -> subprocess.CompletedProcess[str]:
            calls.append(command)
            if command[:3] == ["git", "rev-parse", "--is-shallow-repository"]:
                return subprocess.CompletedProcess(command, 0, "true\n", "")
            if command[:2] == ["git", "fetch"] and any("/merge:" in arg for arg in command):
                return subprocess.CompletedProcess(
                    command, 128, "",
                    "fatal: couldn't find remote ref refs/pull/7882/merge\n",
                )
            return subprocess.CompletedProcess(command, 0, "", "")

        with (
            mock.patch.object(hydration, "required_commits", return_value=[revision]),
            mock.patch.object(hydration, "is_commit", return_value=True),
            fake_git(run),
            mock.patch.dict(os.environ, {"GITHUB_REF": "refs/pull/7882/merge"}),
        ):
            self.assertEqual(hydration.hydrate(pathlib.Path("/repo"), "origin"), (1, 0))

        fetches = [command for command in calls if command[:2] == ["git", "fetch"]]
        self.assertEqual(len(fetches), 2)
        self.assertIn(
            "+refs/pull/7882/merge:refs/pulp-ci/gpu-provenance/event", fetches[0]
        )
        self.assertIn(
            "+refs/pull/7882/head:refs/pulp-ci/gpu-provenance/event", fetches[1]
        )

    def test_unfetchable_event_refs_defer_to_the_ancestry_invariant(self) -> None:
        """No candidate ref resolves, so the ancestry check is the only verdict.

        Ref availability is not provenance. The run must not go red merely
        because GitHub has no merge ref, and it must still go red when the
        history it was supposed to reconnect really is missing.
        """
        revision = "a" * 40

        def run_with_ancestry(
            ancestor_rc: int,
        ):
            def run(command: list[str], **_kwargs: object) -> subprocess.CompletedProcess[str]:
                if command[:3] == ["git", "rev-parse", "--is-shallow-repository"]:
                    return subprocess.CompletedProcess(command, 0, "true\n", "")
                if command[:2] == ["git", "fetch"]:
                    return subprocess.CompletedProcess(
                        command, 128, "", "fatal: couldn't find remote ref\n")
                if command[:2] == ["git", "merge-base"]:
                    return subprocess.CompletedProcess(command, ancestor_rc, "", "")
                return subprocess.CompletedProcess(command, 0, "", "")
            return run

        for ancestor_rc, expect_raise in ((0, False), (1, True)):
            with self.subTest(ancestor_rc=ancestor_rc):
                with (
                    mock.patch.object(hydration, "required_commits", return_value=[revision]),
                    mock.patch.object(hydration, "is_commit", return_value=True),
                    fake_git(run_with_ancestry(ancestor_rc)),
                    mock.patch.dict(os.environ, {"GITHUB_REF": "refs/pull/7882/merge"}),
                ):
                    if expect_raise:
                        with self.assertRaisesRegex(
                            hydration.HydrationError, "not ancestors of HEAD"
                        ):
                            hydration.hydrate(pathlib.Path("/repo"), "origin")
                    else:
                        self.assertEqual(
                            hydration.hydrate(pathlib.Path("/repo"), "origin"), (1, 0)
                        )

    def test_a_hung_fetch_times_out_into_the_ancestry_invariant(self) -> None:
        """A fetch that never returns is bounded and treated as unfetchable.

        The ancestry check then decides, exactly as for a missing ref: green
        when the pinned commits are ancestors, red when they are not.
        """
        revision = "a" * 40
        seen_timeouts: list[object] = []

        def run_with_ancestry(ancestor_rc: int):
            def run(command: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
                if command[:3] == ["git", "rev-parse", "--is-shallow-repository"]:
                    return subprocess.CompletedProcess(command, 0, "true\n", "")
                if command[:2] == ["git", "fetch"]:
                    seen_timeouts.append(kwargs.get("timeout"))
                    raise subprocess.TimeoutExpired(command, kwargs.get("timeout") or 0)
                if command[:2] == ["git", "merge-base"]:
                    return subprocess.CompletedProcess(command, ancestor_rc, "", "")
                return subprocess.CompletedProcess(command, 0, "", "")
            return run

        for ancestor_rc, expect_raise in ((0, False), (1, True)):
            with self.subTest(ancestor_rc=ancestor_rc):
                err = io.StringIO()
                with (
                    mock.patch.object(hydration, "required_commits", return_value=[revision]),
                    mock.patch.object(hydration, "is_commit", return_value=True),
                    fake_git(run_with_ancestry(ancestor_rc)),
                    mock.patch.dict(os.environ, {"GITHUB_REF": "refs/pull/7882/merge"}),
                    contextlib.redirect_stderr(err),
                ):
                    if expect_raise:
                        with self.assertRaisesRegex(
                            hydration.HydrationError, "not ancestors of HEAD"
                        ):
                            hydration.hydrate(pathlib.Path("/repo"), "origin")
                    else:
                        self.assertEqual(
                            hydration.hydrate(pathlib.Path("/repo"), "origin"), (1, 0)
                        )
                self.assertIn("did not finish within", err.getvalue())
        # Every fetch carried a bound inside the shared budget; an unbounded
        # call is the defect.
        self.assertTrue(seen_timeouts)
        self.assertTrue(
            all(t is not None and 0 < t <= hydration.FETCH_TIMEOUT_SECONDS
                for t in seen_timeouts),
            seen_timeouts)

    def test_a_hung_queue_ref_leaves_time_for_the_event_commit(self) -> None:
        queue = "refs/heads/gh-readonly-queue/main/pr-12-" + "b" * 40
        sha = "c" * 40
        env = {"GITHUB_REF": queue, "GITHUB_SHA": sha}
        for refetch in (False, True):
            for rescue in (True, False):
                with self.subTest(refetch=refetch, rescue=rescue):
                    clock = 0.0
                    attempts = []
                    recovered = False

                    def run(command, **kwargs):
                        nonlocal clock, recovered
                        if command[1] == "rev-parse":
                            return subprocess.CompletedProcess(command, 0, str(not refetch).lower(), "")
                        if command[1] == "fetch":
                            self.assertEqual("--refetch" in command, refetch)
                            timeout = kwargs["timeout"]
                            self.assertGreater(timeout, 0)
                            self.assertLessEqual(clock + timeout, hydration.FETCH_TIMEOUT_SECONDS)
                            attempts.append(command[-1].split(":")[0])
                            if not rescue or attempts[-1] != "+" + sha:
                                clock += timeout
                                raise subprocess.TimeoutExpired(command, timeout)
                            recovered = True
                        if command[1] == "cat-file" and not (refetch or recovered):
                            return subprocess.CompletedProcess(command, 1, "", "")
                        if command[1] == "ls-tree" and not recovered:
                            return subprocess.CompletedProcess(command, 1, "", "")
                        return subprocess.CompletedProcess(command, 0, "", "")

                    with (
                        mock.patch.dict(os.environ, env),
                        mock.patch.object(hydration, "required_commits", return_value=["a" * 40]),
                        fake_git(run),
                        mock.patch.object(hydration.time, "monotonic", side_effect=lambda: clock),
                        contextlib.redirect_stderr(io.StringIO()),
                    ):
                        if rescue:
                            result = hydration.hydrate(pathlib.Path("/repo"), "origin")
                            self.assertEqual(result, (1, 0 if refetch else 1))
                        else:
                            error = "unreadable trees" if refetch else "remain unresolved"
                            with self.assertRaisesRegex(hydration.HydrationError, error):
                                hydration.hydrate(pathlib.Path("/repo"), "origin")
                    self.assertEqual(attempts, ["+" + queue, "+" + sha])

    def test_retry_rechecks_shallow_state_after_timeout(self) -> None:
        env = {"GITHUB_REF": "refs/heads/main", "GITHUB_SHA": "b" * 40}
        for refetch in (False, True):
            with self.subTest(refetch=refetch):
                attempts = []

                def run(command, **kwargs):
                    if command[1] == "rev-parse":
                        return subprocess.CompletedProcess(command, 0, "false" if attempts else "true", "")
                    if command[1] == "fetch":
                        attempts.append(command)
                        if len(attempts) == 1:
                            # Git removed its shallow boundary before the timeout.
                            raise subprocess.TimeoutExpired(command, kwargs["timeout"])
                    return subprocess.CompletedProcess(command, 0, "", "")

                with (
                    mock.patch.dict(os.environ, env),
                    mock.patch.object(hydration, "required_commits", return_value=["a" * 40]),
                    fake_git(run),
                ):
                    root = pathlib.Path("/repo")
                    if refetch:
                        failures = hydration.refetch_event_history(root, "origin", time.monotonic() + 30)
                        self.assertEqual(failures, [])
                    else:
                        self.assertEqual(hydration.hydrate(root, "origin"), (1, 0))
                self.assertEqual(len(attempts), 2)
                self.assertIn("--unshallow", attempts[0])
                self.assertNotIn("--unshallow", attempts[1])
                self.assertEqual("--refetch" in attempts[1], refetch)
                self.assertTrue(attempts[1][-1].startswith("+" + env["GITHUB_SHA"] + ":"))

    def test_probe_timeout_skips_to_the_next_candidate(self) -> None:
        calls: list[list[str]] = []

        def run(command: list[str], **_kwargs: object) -> subprocess.CompletedProcess[str]:
            calls.append(command)
            return subprocess.CompletedProcess(command, 0, "", "")

        with (
            mock.patch.dict(os.environ, {"GITHUB_REF": "refs/pull/7882/merge"}),
            mock.patch.object(hydration, "required_commits", return_value=["a" * 40]),
            mock.patch.object(hydration, "is_commit", return_value=True),
            mock.patch.object(
                hydration, "is_shallow",
                side_effect=[True, hydration.ShallowProbeTimeout("probe"), False],
            ),
            fake_git(run),
        ):
            self.assertEqual(hydration.hydrate(pathlib.Path("/repo"), "origin"), (1, 0))
        fetches = [command for command in calls if command[:2] == ["git", "fetch"]]
        self.assertEqual(len(fetches), 1)
        self.assertIn("+refs/pull/7882/head:refs/pulp-ci/gpu-provenance/event", fetches[0])

    @unittest.skipUnless(os.name == "posix", "POSIX lock recovery")
    def test_forced_stop_refuses_retry_when_shallow_lock_survives(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cwd = pathlib.Path(tmp)
            (cwd / ".git").mkdir()
            lock = cwd / ".git" / "shallow.lock"
            proc = mock.Mock(stdout=None, stderr=None, returncode=-signal.SIGKILL)
            proc.communicate.side_effect = subprocess.TimeoutExpired(["git"], 0.01)
            def stop(_proc: object, _grace: float) -> None:
                lock.touch()
            with (
                mock.patch.object(subprocess, "Popen", return_value=proc),
                mock.patch.object(hydration, "stop_fetch_group", side_effect=stop),
                self.assertRaisesRegex(hydration.HydrationError, "refusing to retry"),
            ):
                hydration.run_fetch(["git", "fetch"], cwd=cwd, timeout=0.01)
            self.assertTrue(lock.exists())

    @unittest.skipUnless(os.name == "posix", "POSIX lock recovery")
    def test_preexisting_shallow_lock_is_preserved(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cwd = pathlib.Path(tmp)
            (cwd / ".git").mkdir()
            lock = cwd / ".git" / "shallow.lock"
            lock.touch()
            proc = mock.Mock(stdout=None, stderr=None, returncode=-signal.SIGKILL)
            proc.communicate.side_effect = subprocess.TimeoutExpired(["git"], 0.01)
            with (
                mock.patch.object(subprocess, "Popen", return_value=proc),
                mock.patch.object(hydration, "stop_fetch_group"),
                self.assertRaisesRegex(hydration.HydrationError, "refusing to retry"),
            ):
                hydration.run_fetch(["git", "fetch"], cwd=cwd, timeout=0.01)
            self.assertTrue(lock.exists())

    def test_refetch_probe_timeout_reaches_event_sha(self) -> None:
        event_sha = "c" * 40
        attempts: list[list[str]] = []

        def run(command: list[str], **_kwargs: object) -> subprocess.CompletedProcess[str]:
            if command[:2] == ["git", "fetch"]:
                attempts.append(command)
                if event_sha in command[-1]:
                    return subprocess.CompletedProcess(command, 0, "", "")
                return subprocess.CompletedProcess(command, 128, "", "unavailable")
            return subprocess.CompletedProcess(command, 0, "", "")

        with (
            mock.patch.dict(
                os.environ,
                {"GITHUB_REF": "refs/pull/7882/merge", "GITHUB_SHA": event_sha},
            ),
            mock.patch.object(
                hydration, "is_shallow",
                side_effect=[hydration.ShallowProbeTimeout("probe"), False, False],
            ),
            fake_git(run),
        ):
            self.assertEqual(
                hydration.refetch_event_history(pathlib.Path("/repo"), "origin", time.monotonic() + 30),
                [],
            )
        self.assertEqual(len(attempts), 2)
        self.assertIn(event_sha, attempts[-1][-1])

    def test_refetch_probe_exhaustion_continues_to_the_next_candidate(self) -> None:
        event_sha = "c" * 40
        clock = 0.0
        probe_count = 0
        fetched: list[list[str]] = []

        def monotonic() -> float:
            return clock

        def probe(_root: pathlib.Path, timeout: float) -> bool:
            nonlocal clock, probe_count
            self.assertEqual(timeout, 150.0)
            if probe_count == 0:
                clock += 150.0
            probe_count += 1
            return False

        def run(command: list[str], **_kwargs: object) -> subprocess.CompletedProcess[str]:
            if command[:2] == ["git", "fetch"]:
                fetched.append(command)
                return subprocess.CompletedProcess(command, 0, "", "")
            return subprocess.CompletedProcess(command, 0, "", "")

        with (
            mock.patch.dict(
                os.environ,
                {"GITHUB_REF": "refs/heads/main", "GITHUB_SHA": event_sha},
            ),
            mock.patch.object(hydration.time, "monotonic", side_effect=monotonic),
            mock.patch.object(hydration, "is_shallow", side_effect=probe),
            mock.patch.object(hydration, "run_fetch", side_effect=run),
        ):
            self.assertEqual(
                hydration.refetch_event_history(pathlib.Path("/repo"), "origin", 300.0),
                [],
            )
        self.assertEqual(len(fetched), 1)
        self.assertIn(event_sha, fetched[0][-1])

    def test_hydrate_probe_exhaustion_continues_to_the_next_candidate(self) -> None:
        event_sha = "c" * 40
        clock = 0.0
        probe_count = 0
        fetched: list[list[str]] = []

        def monotonic() -> float:
            return clock

        def probe(_root: pathlib.Path, timeout: float) -> bool:
            nonlocal clock, probe_count
            if probe_count == 0:
                self.assertEqual(timeout, hydration.FETCH_TIMEOUT_SECONDS)
                probe_count += 1
                return True
            self.assertEqual(timeout, 150.0)
            if probe_count == 1:
                clock += 150.0
            probe_count += 1
            return False

        def run(command: list[str], **_kwargs: object) -> subprocess.CompletedProcess[str]:
            if command[:2] == ["git", "fetch"]:
                fetched.append(command)
            return subprocess.CompletedProcess(command, 0, "", "")

        with (
            mock.patch.dict(
                os.environ,
                {"GITHUB_REF": "refs/heads/main", "GITHUB_SHA": event_sha},
            ),
            mock.patch.object(hydration.time, "monotonic", side_effect=monotonic),
            mock.patch.object(hydration, "required_commits", return_value=["a" * 40]),
            mock.patch.object(hydration, "is_commit", return_value=True),
            mock.patch.object(hydration, "is_shallow", side_effect=probe),
            mock.patch.object(hydration, "tree_readable", return_value=True),
            fake_git(run),
        ):
            self.assertEqual(hydration.hydrate(pathlib.Path("/repo"), "origin"), (1, 0))
        self.assertEqual(len(fetched), 1)
        self.assertIn(event_sha, fetched[0][-1])

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_posix_grace_wait_error_still_escalates_and_reaps(self) -> None:
        proc = mock.Mock(pid=123, returncode=-signal.SIGKILL)
        proc.wait.side_effect = [OSError("grace wait"), None]
        with (
            mock.patch.object(hydration.os, "killpg") as killpg,
            mock.patch.object(hydration, "group_gone", return_value=True),
        ):
            hydration.stop_fetch_group(proc, 0.1)
        self.assertEqual(
            killpg.call_args_list,
            [mock.call(proc.pid, signal.SIGTERM), mock.call(proc.pid, signal.SIGKILL)],
        )

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_group_gone_accepts_only_zombie_members_after_eperm(self) -> None:
        with (
            mock.patch.object(hydration.sys, "platform", "darwin"),
            mock.patch.object(hydration.os, "killpg", side_effect=PermissionError),
            mock.patch.object(hydration.contained, "group_is_zombie_only", return_value=True),
        ):
            self.assertTrue(hydration.group_gone(123, time.monotonic()))

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_group_gone_keeps_live_members_as_failure_after_eperm(self) -> None:
        with (
            mock.patch.object(hydration.sys, "platform", "darwin"),
            mock.patch.object(hydration.os, "killpg", side_effect=PermissionError),
            mock.patch.object(hydration.contained, "group_is_zombie_only", return_value=False),
        ):
            self.assertFalse(hydration.group_gone(123, time.monotonic()))

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_group_gone_keeps_unreadable_members_as_failure_after_eperm(self) -> None:
        with (
            mock.patch.object(hydration.sys, "platform", "darwin"),
            mock.patch.object(hydration.os, "killpg", side_effect=PermissionError),
            mock.patch.object(hydration.contained, "group_is_zombie_only", return_value=None),
        ):
            self.assertFalse(hydration.group_gone(123, time.monotonic()))

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_group_gone_accepts_esrch(self) -> None:
        with mock.patch.object(
            hydration.os, "killpg", side_effect=ProcessLookupError
        ):
            self.assertTrue(hydration.group_gone(123, time.monotonic()))

    def test_group_gone_limits_inspection_frequency(self) -> None:
        now = 0.0
        inspections = []

        def sleep(seconds):
            nonlocal now
            now += seconds

        def inspect(_pid):
            inspections.append(now)
            return False

        with (
            mock.patch.object(hydration.sys, "platform", "darwin"),
            mock.patch.object(hydration.os, "killpg", side_effect=PermissionError),
            mock.patch.object(hydration.time, "monotonic", side_effect=lambda: now),
            mock.patch.object(hydration.time, "sleep", side_effect=sleep),
            mock.patch.object(hydration.contained, "group_is_zombie_only", side_effect=inspect),
        ):
            self.assertFalse(hydration.group_gone(123, 0.6))

        self.assertEqual(len(inspections), 3)
        for earlier, later in zip(inspections, inspections[1:]):
            self.assertGreaterEqual(later - earlier, 0.25)

    @unittest.skipUnless(os.name == "posix", "POSIX ps fixture")
    def test_post_kill_inspection_can_finish_after_grace(self) -> None:
        for answers in (True, False):
            with self.subTest(answers=answers), tempfile.TemporaryDirectory() as tmp:
                ps_code = (
                    "import time; time.sleep(1); print('123 123 Z')"
                    if answers else "import time; time.sleep(60)"
                )
                ps = pathlib.Path(tmp) / "ps"
                ps.write_text(
                    f"#!/bin/sh\nexec {shlex.quote(sys.executable)} -c {shlex.quote(ps_code)}\n",
                    encoding="utf-8",
                )
                ps.chmod(0o700)
                proc = mock.Mock(pid=123)
                proc.wait.side_effect = [subprocess.TimeoutExpired("git", 0), None]
                with (
                    mock.patch.dict(os.environ, PATH=tmp),
                    mock.patch.object(hydration.sys, "platform", "darwin"),
                    mock.patch.object(
                        hydration.os, "killpg", side_effect=[None, None, PermissionError]
                    ) as killpg,
                ):
                    started = time.monotonic()
                    if answers:
                        hydration.stop_fetch_group(proc, 0)
                    else:
                        with self.assertRaisesRegex(
                            hydration.HydrationError, "survived forced termination"
                        ):
                            hydration.stop_fetch_group(proc, 0)
                    self.assertLess(time.monotonic() - started, 15)
                self.assertEqual(killpg.call_args_list, [
                    mock.call(123, signal.SIGTERM), mock.call(123, signal.SIGKILL), mock.call(123, 0)
                ])

    def test_denied_sigterm_allows_success_when_group_is_gone(self) -> None:
        proc = mock.Mock(pid=123)
        for stop, final_probe in (
            (lambda: hydration.stop_fetch_group(proc, 0), 0),
            (lambda: hydration.contained.terminate_contained(proc), signal.SIGKILL),
        ):
            with (
                self.subTest(final_probe=final_probe),
                mock.patch.object(hydration.os, "name", "posix"),
                mock.patch.object(hydration.sys, "platform", "darwin"),
                mock.patch.object(
                    hydration.os, "killpg", side_effect=[PermissionError, ProcessLookupError]
                ) as killpg,
                mock.patch.object(hydration.contained, "group_is_zombie_only", return_value=False) as inspect,
            ):
                stop()
            inspect.assert_not_called()
            self.assertEqual(killpg.call_args_list, [
                mock.call(123, signal.SIGTERM), mock.call(123, final_probe)
            ])

    def test_contained_sigkill_eperm_checks_group_after_reaping_on_darwin(self) -> None:
        helper = hydration.contained
        for platform, inspected, succeeds in (
            ("darwin", True, True), ("darwin", None, False), ("linux", True, False)
        ):
            with self.subTest(platform=platform, inspected=inspected):
                proc = mock.Mock(pid=123)
                proc.poll.return_value = None
                proc.wait.side_effect = [subprocess.TimeoutExpired("adapter", 2), None]

                def inspect(pid):
                    self.assertEqual(pid, proc.pid)
                    proc.wait.assert_called_with(timeout=helper.TERMINATION_FINAL_SECONDS)
                    self.assertEqual(proc.wait.call_count, 2)
                    return inspected

                with (
                    mock.patch.object(helper.os, "name", "posix"),
                    mock.patch.object(helper.sys, "platform", platform),
                    mock.patch.object(helper.os, "killpg", side_effect=[None, PermissionError]),
                    mock.patch.object(helper, "group_is_zombie_only", side_effect=inspect) as probe,
                ):
                    if succeeds:
                        helper.terminate_contained(proc)
                    else:
                        with self.assertRaises(helper.ProcessTreeTerminationError):
                            helper.terminate_contained(proc)
                if platform == "darwin":
                    probe.assert_called_once_with(proc.pid)
                else:
                    probe.assert_not_called()

    @unittest.skipUnless(sys.platform == "darwin", "Darwin process-group behavior")
    def test_real_zombie_only_group_is_gone_after_eperm(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            marker = pathlib.Path(tmp) / "group"
            child_code = """
import os, pathlib, sys, time
keeper = os.fork()
if keeper != 0:
    os._exit(0)
os.setpgid(0, 0)
reader, writer = os.pipe()
zombie = os.fork()
if zombie == 0:
    os.close(reader)
    os.setpgid(0, os.getsid(0))
    os.write(writer, b'+')
    os._exit(0)
os.close(writer)
joined = os.read(reader, 1)
os.close(reader)
marker = pathlib.Path(sys.argv[1])
ready = marker.with_suffix('.ready')
ready.write_text(str(os.getpid()))
ready.replace(marker)
if joined != b'+':
    os._exit(1)
time.sleep(30)
"""
            leader = subprocess.Popen(
                [sys.executable, "-c", child_code, str(marker)], start_new_session=True
            )
            keeper_pid: int | None = None
            try:
                deadline = time.monotonic() + 3
                while not marker.exists() and time.monotonic() < deadline:
                    time.sleep(0.01)
                self.assertTrue(marker.exists())
                leader.wait(timeout=3)
                keeper_pid = int(marker.read_text(encoding="utf-8"))
                deadline = time.monotonic() + 3
                while time.monotonic() < deadline:
                    try:
                        os.killpg(leader.pid, 0)
                    except PermissionError:
                        break
                    time.sleep(0.01)
                with self.assertRaises(PermissionError):
                    os.killpg(leader.pid, 0)

                launch = subprocess.Popen

                def launch_ps(*args, **kwargs):
                    try:
                        return launch(*args, **kwargs)
                    except OSError as error:
                        self.skipTest(f"cannot start ps: {error}")

                with mock.patch.object(subprocess, "Popen", side_effect=launch_ps):
                    self.assertTrue(hydration.group_gone(leader.pid, time.monotonic()))
            finally:
                if keeper_pid is not None:
                    try:
                        os.kill(keeper_pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                leader.kill()
                leader.wait()

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_posix_final_wait_error_checks_liveness_before_returning(self) -> None:
        proc = mock.Mock(pid=123, returncode=-signal.SIGKILL)
        proc.wait.side_effect = [None, OSError("final wait"), None]
        with (
            mock.patch.object(hydration.os, "killpg") as killpg,
            mock.patch.object(
                hydration, "group_gone", side_effect=[False, True]
            ) as group_gone,
        ):
            hydration.stop_fetch_group(proc, 0.1)
        self.assertEqual(group_gone.call_count, 2)
        self.assertEqual(proc.wait.call_count, 3)
        self.assertEqual(
            killpg.call_args_list,
            [mock.call(proc.pid, signal.SIGTERM), mock.call(proc.pid, signal.SIGKILL)],
        )

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_posix_final_wait_interrupt_reaps_before_propagating(self) -> None:
        proc = mock.Mock(pid=123, returncode=-signal.SIGKILL)
        proc.wait.side_effect = [None, KeyboardInterrupt(), None]
        with (
            mock.patch.object(hydration.os, "killpg") as killpg,
            mock.patch.object(
                hydration, "group_gone", side_effect=[False, True]
            ) as group_gone,
            self.assertRaises(KeyboardInterrupt),
        ):
            hydration.stop_fetch_group(proc, 0.1)
        self.assertEqual(group_gone.call_count, 2)
        self.assertEqual(proc.wait.call_count, 3)
        self.assertEqual(
            killpg.call_args_list,
            [mock.call(proc.pid, signal.SIGTERM), mock.call(proc.pid, signal.SIGKILL)],
        )

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_completed_failed_fetch_refuses_retry_when_shallow_lock_survives(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cwd = pathlib.Path(tmp)
            (cwd / ".git").mkdir()
            lock = cwd / ".git" / "shallow.lock"
            proc = mock.Mock(stdout=None, stderr=None, returncode=128)
            proc.communicate.return_value = ("", "fetch failed")

            def stop(_proc: object, _grace: float) -> None:
                lock.touch()

            with (
                mock.patch.object(subprocess, "Popen", return_value=proc),
                mock.patch.object(hydration, "stop_fetch_group", side_effect=stop),
                self.assertRaisesRegex(hydration.HydrationError, "refusing to retry"),
            ):
                hydration.run_fetch(["git", "fetch"], cwd=cwd, timeout=1)

    def test_git_dir_override_and_relative_marker_use_effective_lock(self) -> None:
        with tempfile.TemporaryDirectory() as tmp, mock.patch.dict(os.environ):
            os.environ.pop("GIT_COMMON_DIR", None)
            cwd = pathlib.Path(tmp)
            (cwd / ".git").mkdir()
            actual = cwd / "other" / "repo"
            actual.mkdir(parents=True)
            (actual.parent / "pointer").write_text("gitdir: repo\n", encoding="utf-8")
            for value in (str(actual), "other/repo", "other/pointer"):
                with self.subTest(value=value):
                    os.environ["GIT_DIR"] = value
                    hydration.ensure_shallow_lock_clear(cwd)
                    lock = actual / "shallow.lock"
                    lock.touch()
                    try:
                        with self.assertRaisesRegex(hydration.HydrationError, "refusing to retry"):
                            hydration.ensure_shallow_lock_clear(cwd)
                    finally:
                        lock.unlink()
            os.environ["GIT_DIR"] = ""
            with self.assertRaisesRegex(hydration.HydrationError, "GIT_DIR"):
                hydration.shallow_lock_path(cwd)

    @unittest.skipUnless(os.name == "posix", "POSIX significant path spaces")
    def test_git_marker_and_commondir_preserve_path_spaces(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cwd = pathlib.Path(tmp)
            for folder in ("repo", " repo ", "common", "common "):
                (cwd / folder).mkdir()
            (cwd / ".git").write_bytes(b"gitdir:  repo \r\n")
            (cwd / " repo " / "commondir").write_bytes(b"../common \n")
            lock = cwd / "common " / "shallow.lock"
            self.assertEqual(hydration.shallow_lock_path(cwd), lock.resolve())
            lock.touch()
            with self.assertRaisesRegex(hydration.HydrationError, "refusing to retry"):
                hydration.ensure_shallow_lock_clear(cwd)
            for bad in (b"gitdir:repo\n", b"gitdir : repo\n", b"gitdir: repo\nextra\n"):
                (cwd / ".git").write_bytes(bad)
                with self.assertRaisesRegex(hydration.HydrationError, "invalid Git dir marker"):
                    hydration.shallow_lock_path(cwd)

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_signal_during_spawn_or_communication_preserves_both_failures(self) -> None:
        def fail(*_args, **_kwargs):
            signal.getsignal(signal.SIGTERM)(signal.SIGTERM, None)
            raise OSError("transport failure")

        previous = signal.getsignal(signal.SIGTERM)
        for spawn_failure in (True, False):
            with (
                self.subTest(spawn=spawn_failure),
                mock.patch.object(subprocess, "Popen") as spawn,
                mock.patch.object(hydration, "stop_fetch_group", side_effect=RuntimeError("reap failure")) as stop,
                mock.patch.object(hydration, "ensure_shallow_lock_clear"),
                contextlib.redirect_stderr(io.StringIO()),
                self.assertRaises(SystemExit) as raised,
            ):
                spawn.side_effect = fail if spawn_failure else None
                spawn.return_value.communicate.side_effect = fail
                hydration.run_fetch(["git"], cwd=pathlib.Path("."), timeout=1)
            self.assertEqual(raised.exception.code, 128 + signal.SIGTERM)
            self.assertIs(signal.getsignal(signal.SIGTERM), previous)
            self.assertEqual(stop.call_count, int(not spawn_failure))
            notes = " ".join(raised.exception.__notes__)
            self.assertIn("transport failure", notes)
            if not spawn_failure:
                self.assertIn("reap failure", notes)

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_final_reap_preserves_interrupt_and_other_error_in_either_order(self) -> None:
        for reverse in (False, True):
            failures = [KeyboardInterrupt(), OSError("reap failure")]
            proc = mock.Mock(pid=123)
            proc.wait.side_effect = [None, *(failures[::-1] if reverse else failures)]
            with (
                self.subTest(reverse=reverse),
                mock.patch.object(os, "killpg"),
                mock.patch.object(hydration, "group_gone", side_effect=[False, False]) as gone,
                self.assertRaises(KeyboardInterrupt) as raised,
            ):
                hydration.stop_fetch_group(proc, 0.1)
            self.assertEqual(gone.call_count, 2)
            self.assertEqual(proc.wait.call_count, 3)
            notes = " ".join(raised.exception.__notes__)
            self.assertIn("reap failure", notes)
            self.assertIn("survived", notes)

    def test_lock_interruption_outranks_earlier_cleanup_failure(self) -> None:
        with mock.patch.object(hydration, "ensure_shallow_lock_clear", side_effect=SystemExit(31)):
            error = hydration._fetch_cleanup_error(
                pathlib.Path("."), mock.Mock(side_effect=RuntimeError("stop failure"))
            )
        self.assertIsInstance(error, SystemExit)
        self.assertEqual(error.code, 31)
        self.assertIn("stop failure", " ".join(error.__notes__))

    def test_windows_interrupted_job_setup_reaps_unassigned_root_and_closes(self) -> None:
        helper = hydration.contained
        cwd = pathlib.Path(".")
        for phase in ("SetInformationJobObject", "AssignProcessToJobObject"):
            kernel = mock.Mock()
            kernel.CreateJobObjectW.return_value = 456
            getattr(kernel, phase).side_effect = KeyboardInterrupt()
            proc = mock.Mock(_handle=123)
            with (
                self.subTest(phase=phase),
                mock.patch.object(helper.os, "name", "nt"),
                mock.patch.object(helper, "_windows_kernel32", return_value=kernel),
                mock.patch.object(helper, "_resume_windows_process") as resume,
                mock.patch.object(subprocess, "Popen", return_value=proc),
                self.assertRaises(KeyboardInterrupt),
            ):
                helper.spawn_contained(["git"], cwd=cwd)
            resume.assert_not_called()
            proc.kill.assert_called_once_with()
            proc.wait.assert_called_once_with(timeout=helper.TERMINATION_FINAL_SECONDS)
            kernel.CloseHandle.assert_called_once_with(mock.ANY)
            self.assertEqual(kernel.CloseHandle.call_args.args[0].value, 456)

    def test_windows_close_preparation_interruption_retries_owned_handle(self) -> None:
        helper = hydration.contained
        proc = mock.Mock()
        setattr(proc, helper.WINDOWS_JOB_ATTRIBUTE, 456)
        kernel = mock.Mock()
        with (
            mock.patch.object(helper, "_windows_kernel32", side_effect=[KeyboardInterrupt(), kernel]),
            self.assertRaises(KeyboardInterrupt),
        ):
            helper._close_windows_job_bounded(proc)
        self.assertIsNone(getattr(proc, helper.WINDOWS_JOB_ATTRIBUTE))
        kernel.CloseHandle.assert_called_once_with(mock.ANY)

    def test_windows_known_close_failure_then_interrupt_preserves_both(self) -> None:
        helper = hydration.contained
        proc = mock.Mock()
        setattr(proc, helper.WINDOWS_JOB_ATTRIBUTE, 456)
        kernel = mock.Mock()
        kernel.CloseHandle.side_effect = [0, KeyboardInterrupt()]
        with (
            mock.patch.object(helper, "_windows_kernel32", return_value=kernel),
            mock.patch.object(helper.ctypes, "get_last_error", return_value=73, create=True),
            self.assertRaises(KeyboardInterrupt) as raised,
        ):
            helper._close_windows_job_bounded(proc)
        self.assertIn("Windows error 73", " ".join(raised.exception.__notes__))
        self.assertEqual(kernel.CloseHandle.call_count, 2)

    def test_windows_control_signal_deferred_until_job_ownership_recorded(self) -> None:
        helper = hydration.contained
        proc = mock.Mock(_handle=123)
        kernel = mock.Mock()
        cwd = pathlib.Path(".")
        previous = signal.default_int_handler
        self.addCleanup(signal.signal, signal.SIGINT, signal.signal(signal.SIGINT, previous))

        def interrupt(*_args):
            signal.getsignal(signal.SIGINT)(signal.SIGINT, None)
            return 456

        kernel.CreateJobObjectW.side_effect = interrupt
        with (
            mock.patch.object(helper.os, "name", "nt"),
            mock.patch.object(helper, "_windows_kernel32", return_value=kernel),
            mock.patch.object(helper, "_resume_windows_process") as resume,
            mock.patch.object(subprocess, "Popen", return_value=proc),
            self.assertRaises(KeyboardInterrupt),
        ):
            helper.spawn_contained(["git"], cwd=cwd)
        self.assertIs(signal.getsignal(signal.SIGINT), previous)
        resume.assert_not_called()
        kernel.CloseHandle.assert_called_once_with(mock.ANY)
        self.assertIsNone(getattr(proc, helper.WINDOWS_JOB_ATTRIBUTE))
        kernel.CloseHandle.reset_mock()
        kernel.CloseHandle.side_effect = interrupt
        setattr(proc, helper.WINDOWS_JOB_ATTRIBUTE, 456)
        with (
            mock.patch.object(helper, "_windows_kernel32", return_value=kernel),
            self.assertRaises(KeyboardInterrupt),
        ):
            helper._close_windows_job_bounded(proc)
        kernel.CloseHandle.assert_called_once_with(mock.ANY)
        self.assertIsNone(getattr(proc, helper.WINDOWS_JOB_ATTRIBUTE))
        self.assertIs(signal.getsignal(signal.SIGINT), previous)

    def test_windows_setup_failure_followed_by_cleanup_interrupt(self) -> None:
        helper = hydration.contained
        cwd = pathlib.Path(".")
        proc = mock.Mock()
        proc.wait.side_effect = SystemExit(63)
        with (
            mock.patch.object(helper.os, "name", "nt"),
            mock.patch.object(subprocess, "Popen", return_value=proc),
            mock.patch.object(helper, "_assign_windows_job", side_effect=OSError("setup failure")),
            mock.patch.object(helper, "_close_windows_job", side_effect=OSError("close failure")),
            self.assertRaises(SystemExit) as raised,
        ):
            helper.spawn_contained(["git"], cwd=cwd)
        self.assertEqual(raised.exception.code, 63)
        notes = " ".join(raised.exception.__notes__)
        self.assertIn("setup failure", notes)
        self.assertIn("close failure", notes)

    def test_windows_fetch_retains_communication_error_on_cleanup_interrupt(self) -> None:
        proc = mock.Mock()
        proc.communicate.side_effect = OSError("pipe failure")
        with (
            mock.patch.object(hydration.contained, "spawn_contained", return_value=proc),
            mock.patch.object(hydration.contained, "terminate_contained", side_effect=KeyboardInterrupt),
            mock.patch.object(hydration, "ensure_shallow_lock_clear", side_effect=OSError("lock failure")),
            self.assertRaises(KeyboardInterrupt) as raised,
        ):
            hydration.run_windows_fetch(["git"], cwd=pathlib.Path("."), timeout=10)
        notes = " ".join(raised.exception.__notes__)
        self.assertIn("pipe failure", notes)
        self.assertIn("lock failure", notes)

    def test_windows_termination_prioritizes_interrupt_over_force_and_timeout(self) -> None:
        helper = hydration.contained
        proc = mock.Mock(pid=123)
        proc.poll.return_value = None
        proc.wait.side_effect = [KeyboardInterrupt(), subprocess.TimeoutExpired(["git"], 2)]
        with (
            mock.patch.object(helper.os, "name", "nt"),
            mock.patch.object(helper, "_terminate_windows_job", side_effect=OSError("force failure")),
            mock.patch.object(helper, "_wait_windows_job_empty"),
            mock.patch.object(helper, "_close_windows_job") as close,
            self.assertRaises(KeyboardInterrupt) as raised,
        ):
            helper.terminate_contained(proc)
        close.assert_called_once_with(proc)
        notes = " ".join(raised.exception.__notes__)
        self.assertIn("force failure", notes)
        self.assertIn("final termination bound", notes)

    def test_linked_worktree_common_lock_is_verified(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cwd = pathlib.Path(tmp)
            gitdir = cwd / "gitdir"
            common = cwd / "common"
            gitdir.mkdir()
            common.mkdir()
            (cwd / ".git").write_text("gitdir: gitdir\n", encoding="utf-8")
            (gitdir / "commondir").write_text("../common\n", encoding="utf-8")
            (common / "shallow.lock").touch()
            with self.assertRaisesRegex(hydration.HydrationError, "refusing to retry"):
                hydration.ensure_shallow_lock_clear(cwd)

    def test_regular_git_dir_common_lock_is_verified(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cwd = pathlib.Path(tmp)
            common = cwd / "common"
            (cwd / ".git").mkdir()
            common.mkdir()
            (cwd / ".git" / "commondir").write_text("../common\n", encoding="utf-8")
            (common / "shallow.lock").touch()
            with self.assertRaisesRegex(hydration.HydrationError, "refusing to retry"):
                hydration.ensure_shallow_lock_clear(cwd)

    @unittest.skipUnless(os.name == "posix", "POSIX fetch cleanup")
    def test_malformed_git_metadata_fails_on_real_fetch_cleanup(self) -> None:
        cases = (
            ("missing .git", lambda cwd: None, "Git metadata is unavailable"),
            ("invalid encoding", lambda cwd: (cwd / ".git").write_bytes(b"\xff"), "invalid encoding"),
            ("NUL", lambda cwd: (cwd / ".git").write_bytes(b"gitdir: x\x00\n"), "contains NUL"),
        )
        for name, prepare, message in cases:
            with self.subTest(name=name), tempfile.TemporaryDirectory() as tmp:
                cwd = pathlib.Path(tmp)
                if name != "missing .git":
                    (cwd / ".git").touch()
                prepare(cwd)
                proc = mock.Mock(stdout=None, stderr=None, returncode=128)
                proc.communicate.return_value = ("", "fetch failed")
                with (
                    mock.patch.object(subprocess, "Popen", return_value=proc),
                    mock.patch.object(hydration, "stop_fetch_group"),
                    self.assertRaisesRegex(hydration.HydrationError, message),
                ):
                    hydration.run_fetch(["git", "fetch"], cwd=cwd, timeout=1)

    @unittest.skipUnless(os.name == "posix", "POSIX symlink metadata")
    def test_broken_git_symlink_fails_on_real_fetch_cleanup(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cwd = pathlib.Path(tmp)
            os.symlink(cwd / "missing-git", cwd / ".git")
            proc = mock.Mock(stdout=None, stderr=None, returncode=128)
            proc.communicate.return_value = ("", "fetch failed")
            with (
                mock.patch.object(subprocess, "Popen", return_value=proc),
                mock.patch.object(hydration, "stop_fetch_group"),
                self.assertRaisesRegex(hydration.HydrationError, "not a directory or regular file"),
            ):
                hydration.run_fetch(["git", "fetch"], cwd=cwd, timeout=1)

    @unittest.skipUnless(os.name == "posix", "POSIX fetch cleanup")
    def test_missing_linked_gitdir_or_commondir_fails_on_real_fetch_cleanup(self) -> None:
        cases = (
            ("gitdir", "gitdir: missing\n", "Git dir is unavailable"),
            ("commondir", "gitdir: gitdir\n", "Git common dir metadata is missing"),
        )
        for name, marker, message in cases:
            with self.subTest(name=name), tempfile.TemporaryDirectory() as tmp:
                cwd = pathlib.Path(tmp)
                (cwd / ".git").write_text(marker, encoding="utf-8")
                if name == "commondir":
                    gitdir = cwd / "gitdir"
                    gitdir.mkdir()
                    (gitdir / "gitdir").write_text("/checkout/.git\n", encoding="utf-8")
                proc = mock.Mock(stdout=None, stderr=None, returncode=128)
                proc.communicate.return_value = ("", "fetch failed")
                with (
                    mock.patch.object(subprocess, "Popen", return_value=proc),
                    mock.patch.object(hydration, "stop_fetch_group"),
                    self.assertRaisesRegex(hydration.HydrationError, message),
                ):
                    hydration.run_fetch(["git", "fetch"], cwd=cwd, timeout=1)

    @unittest.skipUnless(os.name == "posix", "POSIX symlink metadata")
    def test_malformed_linked_commondir_fails_on_real_fetch_cleanup(self) -> None:
        cases = (
            ("encoding", b"\xff", "invalid encoding"),
            ("NUL", b"../common\x00\n", "contains NUL"),
            ("broken symlink", None, "not a regular file"),
        )
        for name, contents, message in cases:
            with self.subTest(name=name), tempfile.TemporaryDirectory() as tmp:
                cwd = pathlib.Path(tmp)
                gitdir = cwd / "gitdir"
                gitdir.mkdir()
                (cwd / ".git").write_text("gitdir: gitdir\n", encoding="utf-8")
                commondir = gitdir / "commondir"
                if contents is None:
                    os.symlink(cwd / "missing-common", commondir)
                else:
                    commondir.write_bytes(contents)
                proc = mock.Mock(stdout=None, stderr=None, returncode=128)
                proc.communicate.return_value = ("", "fetch failed")
                with (
                    mock.patch.object(subprocess, "Popen", return_value=proc),
                    mock.patch.object(hydration, "stop_fetch_group"),
                    self.assertRaisesRegex(hydration.HydrationError, message),
                ):
                    hydration.run_fetch(["git", "fetch"], cwd=cwd, timeout=1)

    @unittest.skipUnless(os.name == "posix", "POSIX fetch cleanup")
    def test_cleanup_preserves_earlier_failure_when_lock_metadata_is_bad(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cwd = pathlib.Path(tmp)
            (cwd / ".git").write_bytes(b"\xff")
            proc = mock.Mock(stdout=None, stderr=None, returncode=128)
            proc.communicate.return_value = ("", "fetch failed")
            with (
                mock.patch.object(subprocess, "Popen", return_value=proc),
                mock.patch.object(
                    hydration, "stop_fetch_group", side_effect=RuntimeError("earlier cleanup")
                ),
                self.assertRaisesRegex(RuntimeError, "earlier cleanup"),
            ):
                hydration.run_fetch(["git", "fetch"], cwd=cwd, timeout=1)

    def test_invalid_linked_worktree_common_metadata_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cwd = pathlib.Path(tmp)
            gitdir = cwd / "gitdir"
            gitdir.mkdir()
            (cwd / ".git").write_text("gitdir: gitdir\n", encoding="utf-8")
            (gitdir / "commondir").mkdir()
            with self.assertRaisesRegex(hydration.HydrationError, "common dir metadata"):
                hydration.ensure_shallow_lock_clear(cwd)

    def test_separate_git_dir_without_commondir_is_valid(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cwd = pathlib.Path(tmp)
            gitdir = cwd / "separate-git-dir"
            gitdir.mkdir()
            (cwd / ".git").write_text("gitdir: separate-git-dir\n", encoding="utf-8")
            hydration.ensure_shallow_lock_clear(cwd)

    def test_linked_worktree_without_commondir_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cwd = pathlib.Path(tmp)
            gitdir = cwd / "worktrees" / "feature"
            gitdir.mkdir(parents=True)
            (cwd / ".git").write_text("gitdir: worktrees/feature\n", encoding="utf-8")
            (gitdir / "gitdir").write_text("/checkout/.git\n", encoding="utf-8")
            with self.assertRaisesRegex(hydration.HydrationError, "common dir metadata"):
                hydration.ensure_shallow_lock_clear(cwd)

    def test_inherited_git_common_dir_is_verified(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cwd = pathlib.Path(tmp)
            (cwd / ".git").mkdir()
            inherited = cwd / "inherited-common"
            inherited.mkdir()
            (inherited / "shallow.lock").touch()
            # A relative environment override starts at the fetch cwd.
            # A commondir file, by contrast, is relative to its Git directory.
            (cwd / ".git" / inherited.name).mkdir()
            for value in (str(inherited), inherited.name):
                with (
                    self.subTest(common=value),
                    mock.patch.dict(os.environ, {"GIT_COMMON_DIR": value}),
                    self.assertRaisesRegex(hydration.HydrationError, "refusing to retry"),
                ):
                    hydration.ensure_shallow_lock_clear(cwd)

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_posix_grace_wait_interrupt_still_escalates_and_reaps(self) -> None:
        proc = mock.Mock(pid=123, returncode=-signal.SIGKILL)
        proc.wait.side_effect = [KeyboardInterrupt(), None]
        with (
            mock.patch.object(hydration.os, "killpg") as killpg,
            mock.patch.object(hydration, "group_gone", return_value=True),
            self.assertRaises(KeyboardInterrupt),
        ):
            hydration.stop_fetch_group(proc, 0.1)
        self.assertEqual(
            killpg.call_args_list,
            [mock.call(proc.pid, signal.SIGTERM), mock.call(proc.pid, signal.SIGKILL)],
        )

    def test_windows_job_closed_on_exit_or_timeout(self) -> None:
        command = ["git", "fetch"]
        for timeout in (False, True):
            with (
                self.subTest(timeout=timeout),
                tempfile.TemporaryDirectory() as tmp,
                mock.patch.object(hydration.contained, "spawn_contained") as spawn,
                mock.patch.object(hydration.contained, "terminate_contained") as stop,
            ):
                cwd = pathlib.Path(tmp)
                (cwd / ".git").mkdir()
                proc = spawn.return_value
                proc.returncode = 4
                if timeout:
                    proc.communicate.side_effect = subprocess.TimeoutExpired(command, 10)
                    with self.assertRaises(subprocess.TimeoutExpired):
                        hydration.run_windows_fetch(command, cwd=cwd, timeout=10)
                else:
                    proc.communicate.return_value = (b"output", "dérivé".encode())
                    result = hydration.run_windows_fetch(command, cwd=cwd, timeout=10)
                    self.assertEqual((result.returncode, result.stdout, result.stderr), (4, "output", "dérivé"))
                stop.assert_called_once_with(proc)
                self.assertEqual(proc.communicate.call_count, 1)
                seconds = proc.communicate.call_args.kwargs["timeout"]
                self.assertGreater(seconds, 0)
                self.assertLess(seconds, 10)

    def test_windows_termination_does_not_retry_close_with_unknown_outcome(self) -> None:
        helper = hydration.contained
        proc = mock.Mock()
        proc.poll.return_value = 1
        setattr(proc, helper.WINDOWS_JOB_ATTRIBUTE, 123)
        kernel32 = mock.Mock()
        kernel32.TerminateJobObject.return_value = 1
        # The old test assumed an interrupt proved that CloseHandle did not
        # run. An interrupt leaves native success unknown, so retrying the
        # numeric handle could close a recycled handle.
        kernel32.CloseHandle.side_effect = KeyboardInterrupt()
        with (
            mock.patch.object(helper, "_windows_kernel32", return_value=kernel32),
            mock.patch.object(helper.os, "name", "nt"),
            mock.patch.object(helper, "_wait_windows_job_empty"),
            self.assertRaises(KeyboardInterrupt),
        ):
            helper.terminate_contained(proc)
        self.assertFalse(isinstance(getattr(proc, helper.WINDOWS_JOB_ATTRIBUTE), int))
        self.assertEqual(kernel32.CloseHandle.call_count, 1)

    def test_windows_termination_closes_a_successful_job_once(self) -> None:
        helper = hydration.contained
        proc = mock.Mock()
        proc.poll.return_value = 1
        setattr(proc, helper.WINDOWS_JOB_ATTRIBUTE, 456)
        kernel32 = mock.Mock()
        kernel32.TerminateJobObject.return_value = 1
        kernel32.CloseHandle.return_value = 1
        with (
            mock.patch.object(helper, "_windows_kernel32", return_value=kernel32),
            mock.patch.object(helper.os, "name", "nt"),
            mock.patch.object(helper, "_wait_windows_job_empty"),
        ):
            helper.terminate_contained(proc)
        self.assertIsNone(getattr(proc, helper.WINDOWS_JOB_ATTRIBUTE))
        kernel32.CloseHandle.assert_called_once_with(mock.ANY)

    def test_windows_completed_failed_fetch_checks_shallow_lock(self) -> None:
        command = ["git", "fetch"]
        with tempfile.TemporaryDirectory() as tmp:
            cwd = pathlib.Path(tmp)
            (cwd / ".git").mkdir()
            lock = cwd / ".git" / "shallow.lock"
            with (
                mock.patch.object(hydration.contained, "spawn_contained") as spawn,
                mock.patch.object(
                    hydration.contained,
                    "terminate_contained",
                    side_effect=lambda _proc: lock.touch(),
                ),
            ):
                proc = spawn.return_value
                proc.returncode = 128
                proc.communicate.return_value = (b"", b"fetch failed")
                with self.assertRaisesRegex(hydration.HydrationError, "refusing to retry"):
                    hydration.run_windows_fetch(command, cwd=cwd, timeout=10)

    def test_interrupted_job_assignment_reaps_suspended_process(self) -> None:
        owned = pathlib.Path(".")
        helper = hydration.contained
        with (
            mock.patch.object(helper.os, "name", "nt"),
            mock.patch.object(subprocess, "Popen") as spawn,
            mock.patch.object(helper, "_assign_windows_job", side_effect=KeyboardInterrupt),
            mock.patch.object(helper, "_resume_windows_process") as resume,
            mock.patch.object(helper, "_close_windows_job") as close,
            self.assertRaises(KeyboardInterrupt),
        ):
            helper.spawn_contained(["git"], cwd=owned)
        proc = spawn.return_value
        resume.assert_not_called()
        proc.kill.assert_called_once_with()
        proc.wait.assert_called_once_with(timeout=helper.TERMINATION_FINAL_SECONDS)
        close.assert_called_once_with(proc)

    def test_grace_wait_error_still_terminates_and_closes_job(self) -> None:
        helper = hydration.contained
        proc = mock.Mock()
        proc.poll.return_value = None
        proc.wait.side_effect = [OSError("grace wait"), 1]
        with (
            mock.patch.object(helper.os, "name", "nt"),
            mock.patch.object(helper, "_terminate_windows_job") as stop,
            mock.patch.object(helper, "_wait_windows_job_empty") as empty,
            mock.patch.object(helper, "_close_windows_job") as close,
        ):
            helper.terminate_contained(proc)
        stop.assert_called_once_with(proc)
        empty.assert_called_once_with(proc, helper.TERMINATION_FINAL_SECONDS)
        close.assert_called_once_with(proc)

    def test_windows_initial_poll_interrupt_still_cleans_up(self) -> None:
        helper = hydration.contained
        proc = mock.Mock()
        proc.poll.side_effect = [KeyboardInterrupt(), None, None]
        proc.wait.return_value = 1
        with (
            mock.patch.object(helper.os, "name", "nt"),
            mock.patch.object(helper, "_terminate_windows_job") as stop,
            mock.patch.object(helper, "_wait_windows_job_empty") as empty,
            mock.patch.object(helper, "_close_windows_job") as close,
            self.assertRaises(KeyboardInterrupt),
        ):
            helper.terminate_contained(proc)
        stop.assert_called_once_with(proc)
        self.assertEqual(proc.wait.call_count, 2)
        proc.wait.assert_has_calls([
            mock.call(timeout=helper.TERMINATION_GRACE_SECONDS),
            mock.call(timeout=helper.TERMINATION_FINAL_SECONDS),
        ])
        empty.assert_called_once_with(proc, helper.TERMINATION_FINAL_SECONDS)
        close.assert_called_once_with(proc)

    def test_windows_job_empty_interrupt_still_closes_job(self) -> None:
        helper = hydration.contained
        proc = mock.Mock()
        proc.poll.return_value = 1
        with (
            mock.patch.object(helper.os, "name", "nt"),
            mock.patch.object(helper, "_wait_windows_job_empty", side_effect=KeyboardInterrupt),
            mock.patch.object(helper, "_close_windows_job") as close,
            self.assertRaises(KeyboardInterrupt),
        ):
            helper.terminate_contained(proc)
        close.assert_called_once_with(proc)

    def test_windows_cleanup_fits_the_candidate_budget(self) -> None:
        with mock.patch.object(hydration.contained, "spawn_contained") as spawn:
            with self.assertRaises(subprocess.TimeoutExpired):
                hydration.run_windows_fetch(["git"], cwd=pathlib.Path("."), timeout=0.5)
            spawn.assert_not_called()

    def test_failed_job_cleanup_stops_retries(self) -> None:
        with (
            mock.patch.object(hydration.contained, "spawn_contained") as spawn,
            mock.patch.object(hydration.contained, "terminate_contained") as stop,
        ):
            spawn.return_value.communicate.side_effect = subprocess.TimeoutExpired(["git"], 15)
            stop.side_effect = hydration.contained.ProcessTreeTerminationError("cannot close job")
            with self.assertRaisesRegex(hydration.HydrationError, "cannot close job"):
                hydration.run_windows_fetch(["git"], cwd=pathlib.Path("."), timeout=15)

    def test_shallow_probe_is_charged_to_deadline(self) -> None:
        clock = 0.0

        def probe(*args, **kwargs):
            nonlocal clock
            self.assertEqual(kwargs["timeout"], 10)
            clock += 2
            return subprocess.CompletedProcess(args, 0, "false", "")

        with (
            mock.patch.dict(os.environ, {"GITHUB_SHA": ""}),
            mock.patch.object(hydration.time, "monotonic", side_effect=lambda: clock),
            mock.patch.object(subprocess, "run", side_effect=probe),
        ):
            ref = "refs/heads/main"
            attempts = list(hydration.fetch_attempts(pathlib.Path("."), ref, 10.0))
            self.assertEqual(attempts, [(ref, 8.0, [])])

    def test_probe_and_fetch_share_one_candidate_budget(self) -> None:
        clock = 0.0
        probe_count = 0

        def monotonic() -> float:
            return clock

        def probe(_root: pathlib.Path, timeout: float) -> bool:
            nonlocal clock, probe_count
            self.assertEqual(timeout, 150.0)
            if probe_count == 0:
                clock += 80.0
            probe_count += 1
            return False

        with (
            mock.patch.dict(os.environ, {"GITHUB_SHA": ""}),
            mock.patch.object(hydration.time, "monotonic", side_effect=monotonic),
            mock.patch.object(hydration, "is_shallow", side_effect=probe),
        ):
            attempts = hydration.fetch_attempts(
                pathlib.Path("."), "refs/pull/7882/merge", 300.0
            )
            first = next(attempts)
            clock += first[1]
            second = next(attempts)
        self.assertEqual(first[1], 70.0)
        self.assertEqual(second[1], 150.0)

    def test_unreadable_boundary_fails_closed(self) -> None:
        for outcome in (subprocess.TimeoutExpired(["git"], 1),
                        subprocess.CompletedProcess(["git"], 0, "unknown", "")):
            with mock.patch.object(subprocess, "run", side_effect=[outcome]):
                with self.assertRaisesRegex(hydration.HydrationError, "shallow state"):
                    hydration.is_shallow(pathlib.Path("."), 1)

    @unittest.skipUnless(os.name == "nt", "real Windows Job Object")
    def test_windows_transport_inheriting_pipes_cannot_hold_up_timeout(self) -> None:
        child = """
import msvcrt, time
from pathlib import Path
with open("lock", "w+b") as lock:
    msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
    Path("ready").touch()
    time.sleep(30)
"""
        leader = (
            "import subprocess, sys; "
            "subprocess.Popen([sys.executable, '-S', '-c', sys.argv[1]], "
            "stdout=sys.stdout, stderr=sys.stderr)"
        )
        with tempfile.TemporaryDirectory() as tmp:
            cwd = pathlib.Path(tmp)
            (cwd / ".git").mkdir()
            start = time.monotonic()
            with self.assertRaises(subprocess.TimeoutExpired):
                hydration.run_fetch([sys.executable, "-S", "-c", leader, child], cwd=cwd, timeout=12)
            self.assertTrue((cwd / "ready").exists())
            self.assertLess(time.monotonic() - start, 15)
            import msvcrt
            with (cwd / "lock").open("r+b") as lock:
                msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
                msvcrt.locking(lock.fileno(), msvcrt.LK_UNLCK, 1)

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_cancellation_preserves_exit_and_reports_cleanup_failure(self) -> None:
        proc = mock.Mock(returncode=0)

        def finish(**_kwargs: object) -> tuple[str, str]:
            signal.getsignal(signal.SIGTERM)(signal.SIGTERM, None)
            return "", ""

        error_output = io.StringIO()
        with (
            tempfile.TemporaryDirectory() as tmp,
            mock.patch.object(subprocess, "Popen", return_value=proc),
            mock.patch.object(
                hydration, "stop_fetch_group", side_effect=RuntimeError("reap failed")
            ),
            mock.patch.object(hydration, "ensure_shallow_lock_clear"),
            contextlib.redirect_stderr(error_output),
            self.assertRaises(SystemExit) as exit_code,
        ):
            proc.communicate.side_effect = finish
            hydration.run_fetch(["git"], cwd=pathlib.Path(tmp), timeout=2)
        self.assertEqual(exit_code.exception.code, 128 + signal.SIGTERM)
        self.assertIn("fetch cleanup failed while preserving cancellation", error_output.getvalue())
        self.assertIn("reap failed", error_output.getvalue())

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_timed_out_transport_can_release_its_lock(self) -> None:
        # Simulate Git's lockfile cleanup when it is interrupted during a pack.
        script = """
import signal
import sys
def release(*_):
    with open("state", "w", encoding="utf-8") as output:
        output.write("released")
    sys.exit(0)
signal.signal(signal.SIGTERM, release)
with open("state", "w", encoding="utf-8") as output:
    output.write("locked")
signal.pause()
"""
        with tempfile.TemporaryDirectory() as tmp:
            cwd = pathlib.Path(tmp)
            (cwd / ".git").mkdir()
            with self.assertRaises(subprocess.TimeoutExpired):
                hydration.run_fetch([sys.executable, "-S", "-c", script], cwd=cwd, timeout=2)
            self.assertEqual((cwd / "state").read_text(encoding="utf-8"), "released")

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_transport_ignoring_term_is_force_stopped(self) -> None:
        script = """
import signal
from pathlib import Path
signal.signal(signal.SIGTERM, signal.SIG_IGN)
signal.alarm(8)
Path("ready").touch()
signal.pause()
"""
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(os, "killpg", wraps=os.killpg) as send:
            cwd = pathlib.Path(tmp)
            (cwd / ".git").mkdir()
            started = time.monotonic()
            with self.assertRaises(subprocess.TimeoutExpired):
                hydration.run_fetch([sys.executable, "-S", "-c", script], cwd=cwd, timeout=2)
            self.assertTrue((cwd / "ready").is_file())
            self.assertLess(time.monotonic() - started, 6)
            group = send.call_args_list[0].args[0]
            send.assert_any_call(group, signal.SIGTERM)
            send.assert_any_call(group, signal.SIGKILL)

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_cancelling_supervisor_stops_fetch_and_transport(self) -> None:
        # Cancel only the supervisor, after both descendants can handle TERM.
        # An alarm bounds the fixture even if cancellation forwarding breaks.
        fetch = """
import os, signal, time
from pathlib import Path
supervisor = os.getppid()
role = "fetch"
def release(*_):
    if role == "transport":
        time.sleep(0.15)
    Path(role).touch()
    raise SystemExit(0)
signal.signal(signal.SIGTERM, release)
if os.fork() == 0:
    role = "transport"
    os.kill(supervisor, signal.SIGTERM)
signal.alarm(5)
signal.pause()
"""
        supervisor = """
import sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
import hydrate_gpu_provenance_commits as hydration
hydration.run_fetch([sys.executable, "-S", "-c", sys.argv[2]], cwd=Path.cwd(), timeout=10)
"""
        with tempfile.TemporaryDirectory() as tmp:
            scripts = str(pathlib.Path(__file__).resolve().parent)
            result = subprocess.run(
                [sys.executable, "-S", "-c", supervisor, scripts, fetch], cwd=tmp,
                timeout=12, capture_output=True, check=False,
            )
            self.assertEqual(result.returncode, 128 + signal.SIGTERM, result.stderr)
            for role in ("fetch", "transport"):
                self.assertTrue((pathlib.Path(tmp) / role).is_file(), role)

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_cancel_at_eof_still_releases_descendant_lock(self) -> None:
        # The leader exits normally and the transport closes both pipes. Its
        # lock can outlive communicate() unless cancellation reaches the group.
        fetch = """
import os, signal, time
from pathlib import Path
supervisor = os.getppid()
def release(*_):
    Path("lock").unlink()
    raise SystemExit(0)
signal.alarm(6)
if os.fork() == 0:
    signal.alarm(5)
    signal.signal(signal.SIGTERM, release)
    os.close(1)
    os.close(2)
    Path("lock").touch()
    Path("ready").touch()
    os.kill(supervisor, signal.SIGTERM)
    signal.pause()
else:
    while not Path("ready").exists():
        time.sleep(0.005)
"""
        with tempfile.TemporaryDirectory() as tmp:
            cwd = pathlib.Path(tmp)
            with self.assertRaises(SystemExit) as exit_code:
                hydration.run_fetch([sys.executable, "-S", "-c", fetch], cwd=cwd, timeout=10)
            self.assertEqual(exit_code.exception.code, 128 + signal.SIGTERM)
            self.assertTrue((cwd / "ready").exists())
            self.assertFalse((cwd / "lock").exists())

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_cancel_on_completed_communicate_cleans_up_for_any_exit_code(self) -> None:
        def finish(**kwargs):
            signal.getsignal(signal.SIGTERM)(signal.SIGTERM, None)
            return ("", "")

        for status in (0, 128):
            with (
                self.subTest(status=status),
                mock.patch.object(subprocess, "Popen") as popen,
                mock.patch.object(os, "killpg", side_effect=ProcessLookupError) as send,
                self.assertRaises(SystemExit),
            ):
                proc = popen.return_value
                proc.__enter__.return_value = proc
                proc.returncode = status
                proc.communicate.side_effect = finish
                hydration.run_fetch(["git"], cwd=pathlib.Path("."), timeout=2)
            send.assert_any_call(proc.pid, signal.SIGTERM)

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_cancel_during_pipe_close_still_reaps_the_process_group(self) -> None:
        proc = mock.Mock(returncode=0, stderr=None)
        proc.communicate.return_value = ("", "")

        def cancel_on_close() -> None:
            signal.getsignal(signal.SIGTERM)(signal.SIGTERM, None)

        proc.stdout.close.side_effect = cancel_on_close
        with (
            mock.patch.object(subprocess, "Popen", return_value=proc),
            mock.patch.object(os, "killpg", side_effect=ProcessLookupError) as send,
            mock.patch.object(hydration, "group_gone", return_value=True),
            self.assertRaises(SystemExit) as exit_code,
        ):
            hydration.run_fetch(["git"], cwd=pathlib.Path("."), timeout=2)
        self.assertEqual(exit_code.exception.code, 128 + signal.SIGTERM)
        send.assert_any_call(proc.pid, signal.SIGTERM)

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_unreapable_leader_fails_without_unbounded_wait(self) -> None:
        with (
            mock.patch.object(subprocess, "Popen") as popen,
            mock.patch.object(os, "killpg") as send,
            self.assertRaisesRegex(hydration.HydrationError, "reap"),
        ):
            proc = popen.return_value
            proc.__enter__.return_value = proc
            proc.communicate.side_effect = subprocess.TimeoutExpired(["git"], 0.2)
            proc.wait.side_effect = subprocess.TimeoutExpired(["git"], 0.02)
            hydration.run_fetch(["git"], cwd=pathlib.Path("."), timeout=0.2)
        send.assert_any_call(proc.pid, signal.SIGKILL)
        self.assertTrue(proc.wait.called)
        self.assertTrue(all(0 < c.kwargs["timeout"] < 0.2 for c in proc.wait.call_args_list))
        proc.__exit__.assert_not_called()

    @unittest.skipUnless(os.name == "posix", "POSIX signal cleanup")
    def test_cancel_at_timeout_still_reaps_the_process_group(self) -> None:
        # Deliver TERM on the first line after communicate raises, before
        # exception handling can switch the fetch into cleanup mode.
        def on_timeout(frame, event, arg):
            if frame.f_code is hydration.run_fetch.__code__ and event == "exception":
                if arg[0] is subprocess.TimeoutExpired:
                    return cancel_on_next_line
            return on_timeout

        def cancel_on_next_line(frame, event, arg):
            if event == "line":
                signal.getsignal(signal.SIGTERM)(signal.SIGTERM, frame)
            return on_timeout

        with mock.patch.object(subprocess, "Popen") as popen, mock.patch.object(os, "killpg") as send:
            proc = popen.return_value
            proc.communicate.side_effect = subprocess.TimeoutExpired(["git"], 1)
            proc.wait.side_effect = [subprocess.TimeoutExpired(["git"], 0.1), -signal.SIGKILL]
            send.side_effect = [None, None, ProcessLookupError()]
            previous = sys.gettrace()
            try:
                sys.settrace(on_timeout)
                with self.assertRaises(SystemExit) as exit_code:
                    hydration.run_fetch(["git"], cwd=pathlib.Path("/repo"), timeout=1)
            finally:
                sys.settrace(previous)
            self.assertEqual(exit_code.exception.code, 128 + signal.SIGTERM)
            send.assert_any_call(proc.pid, signal.SIGTERM)
            self.assertEqual(proc.wait.call_count, 2)
            send.assert_any_call(proc.pid, signal.SIGKILL)

    def test_unreadable_trees_cannot_restart_a_spent_fetch_budget(self) -> None:
        clock = 0.0

        def run(command, **kwargs):
            nonlocal clock
            if command[1] == "rev-parse":
                return subprocess.CompletedProcess(command, 0, "true", "")
            if command[1] == "fetch":
                self.assertNotIn("--refetch", command)
                clock += kwargs["timeout"]
                raise subprocess.TimeoutExpired(command, kwargs["timeout"])
            return subprocess.CompletedProcess(command, 0, "", "")

        err = io.StringIO()
        with (
            mock.patch.dict(os.environ, {"GITHUB_REF": "refs/heads/main", "GITHUB_SHA": ""}),
            mock.patch.object(hydration, "required_commits", return_value=["a" * 40]),
            mock.patch.object(hydration, "tree_readable", return_value=False),
            mock.patch.object(hydration.time, "monotonic", side_effect=lambda: clock),
            fake_git(run),
            contextlib.redirect_stderr(err),
            self.assertRaisesRegex(hydration.HydrationError, "unreadable trees"),
        ):
            hydration.hydrate(pathlib.Path("/repo"), "origin")
        self.assertIn("refetch budget is spent", err.getvalue())

    def test_a_spent_budget_skips_the_remaining_candidates(self) -> None:
        """Once one hung fetch spends the shared budget, no further fetch runs.

        Each later candidate is recorded as not fetched, and the ancestry check
        still decides the outcome.
        """
        revision = "a" * 40
        clock = [1000.0]
        fetched: list[str] = []

        def run(command: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
            if command[:3] == ["git", "rev-parse", "--is-shallow-repository"]:
                return subprocess.CompletedProcess(command, 0, "true\n", "")
            if command[:2] == ["git", "fetch"]:
                fetched.append(command[-1])
                # The hung fetch consumes the whole budget before timing out.
                clock[0] += hydration.FETCH_TIMEOUT_SECONDS + 1
                raise subprocess.TimeoutExpired(command, kwargs.get("timeout") or 0)
            if command[:2] == ["git", "merge-base"]:
                return subprocess.CompletedProcess(command, 0, "", "")
            return subprocess.CompletedProcess(command, 0, "", "")

        err = io.StringIO()
        with (
            mock.patch.object(hydration, "required_commits", return_value=[revision]),
            mock.patch.object(hydration, "is_commit", return_value=True),
            fake_git(run),
            mock.patch.object(hydration.time, "monotonic", side_effect=lambda: clock[0]),
            mock.patch.dict(
                os.environ,
                {"GITHUB_REF": "refs/pull/7882/merge", "GITHUB_SHA": "b" * 40},
            ),
            contextlib.redirect_stderr(err),
        ):
            self.assertEqual(hydration.hydrate(pathlib.Path("/repo"), "origin"), (1, 0))
        self.assertEqual(len(fetched), 1, fetched)
        self.assertIn("refs/pull/7882/merge", fetched[0])
        self.assertEqual(err.getvalue().count("fetch budget is spent"), 2, err.getvalue())

    def _hydrate_with_fetch_errors(
        self, event_ref: str, errors: dict[str, str], event_sha: str = "",
        commits_present: bool = True,
    ) -> tuple[str, str, BaseException | None]:
        """Run hydrate() where each candidate containing a key fails with its error."""

        def run(command: list[str], **_kwargs: object) -> subprocess.CompletedProcess[str]:
            if command[:3] == ["git", "rev-parse", "--is-shallow-repository"]:
                return subprocess.CompletedProcess(command, 0, "true\n", "")
            if command[:2] == ["git", "fetch"]:
                for needle, error in errors.items():
                    if any(needle in arg for arg in command):
                        return subprocess.CompletedProcess(command, 128, "", error)
            return subprocess.CompletedProcess(command, 0, "", "")

        out, err = io.StringIO(), io.StringIO()
        raised: BaseException | None = None
        with (
            mock.patch.object(hydration, "required_commits", return_value=["a" * 40]),
            mock.patch.object(hydration, "is_commit", return_value=commits_present),
            fake_git(run),
            mock.patch.dict(os.environ, {"GITHUB_REF": event_ref, "GITHUB_SHA": event_sha}),
            contextlib.redirect_stdout(out),
            contextlib.redirect_stderr(err),
        ):
            try:
                hydration.hydrate(pathlib.Path("/repo"), "origin")
            except hydration.HydrationError as error:
                raised = error
        return out.getvalue(), err.getvalue(), raised

    def test_a_vanished_queue_branch_is_a_notice_not_a_fetch_failure(self) -> None:
        queue = "refs/heads/gh-readonly-queue/main/pr-12-" + "b" * 40
        sha = "c" * 40
        # Every candidate fails, so any fetch failure would be reported.
        out, err, raised = self._hydrate_with_fetch_errors(
            queue,
            {
                "gh-readonly-queue": f"fatal: couldn't find remote ref {queue}\n",
                sha: "fatal: unable to access: Could not resolve host: github.com\n",
            },
            event_sha=sha,
        )
        self.assertIsNone(raised)
        self.assertIn("::notice::gpu-provenance-hydration: merge group gone", out)
        self.assertNotIn(queue, err)
        # The event commit's failure is a real transport error and stays one.
        self.assertIn(f"WARN: bounded fetch failed: {sha}: fatal: unable to access", err)

    def test_other_queue_branch_errors_stay_fetch_failures(self) -> None:
        queue = "refs/heads/gh-readonly-queue/main/pr-12-" + "b" * 40
        out, err, _ = self._hydrate_with_fetch_errors(
            queue, {"gh-readonly-queue": "fatal: Could not resolve host: github.com\n"}
        )
        self.assertNotIn("merge group gone", out)
        self.assertIn(f"WARN: bounded fetch failed: {queue}: fatal: Could not resolve host", err)

    def test_a_missing_non_queue_ref_stays_a_fetch_failure(self) -> None:
        out, err, _ = self._hydrate_with_fetch_errors(
            "refs/heads/main",
            {"refs/heads/main": "fatal: couldn't find remote ref refs/heads/main\n"},
        )
        self.assertNotIn("merge group gone", out)
        self.assertIn("WARN: bounded fetch failed: refs/heads/main", err)

    def test_unresolved_commits_after_a_gone_group_still_fail_and_say_why(self) -> None:
        queue = "refs/heads/gh-readonly-queue/main/pr-12-" + "b" * 40

        _, _, raised = self._hydrate_with_fetch_errors(
            queue,
            {"gh-readonly-queue": f"fatal: couldn't find remote ref {queue}\n"},
            commits_present=False,
        )
        self.assertIsInstance(raised, hydration.HydrationError)
        self.assertIn("remain unresolved", str(raised))
        self.assertIn("merge group this run validated is gone", str(raised))

    def test_only_a_merge_ref_gains_a_head_fallback(self) -> None:
        self.assertEqual(
            hydration.event_ref_candidates("refs/pull/12/merge"),
            ["refs/pull/12/merge", "refs/pull/12/head"],
        )
        for exact in ("refs/heads/main", "refs/pull/12/head",
                      "refs/heads/gh-readonly-queue/main/pr-12-abc"):
            self.assertEqual(hydration.event_ref_candidates(exact), [exact])

    def test_shallow_checkout_without_exact_event_ref_fails_closed(self) -> None:
        with (
            mock.patch.object(hydration, "required_commits", return_value=["a" * 40]),
            mock.patch.object(hydration, "is_commit", return_value=True),
            mock.patch.object(
                hydration.subprocess, "run",
                return_value=subprocess.CompletedProcess([], 0, "true\n", ""),
            ),
            mock.patch.dict(os.environ, {}, clear=True),
        ):
            with self.assertRaises(hydration.HydrationError):
                hydration.hydrate(pathlib.Path("/repo"), "origin")


class VerifyOnlyTests(unittest.TestCase):
    """The push-time arm's plumbing, mocked where mocking is honest.

    What the checkout holds is a question only real git can answer, so the
    adjudication itself is covered against real repositories next door. What
    belongs here is the contract the arm owes its callers: that it dispatches
    away from hydration, and that it never reaches the network.
    """

    def run_main(self, argv: list[str]) -> tuple[int, str]:
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr), contextlib.redirect_stdout(io.StringIO()):
            code = hydration.main(argv)
        return code, stderr.getvalue()

    def test_verify_only_dispatches_away_from_hydration(self) -> None:
        with (
            mock.patch.object(hydration, "verify", return_value=([], [], None, None)),
            mock.patch.object(hydration, "hydrate") as hydrate,
        ):
            code, _ = self.run_main(["--root", "/repo", "--verify-only"])
        self.assertEqual(code, 0)
        hydrate.assert_not_called()

    def test_verify_only_reports_a_broken_pin_as_failure(self) -> None:
        with mock.patch.object(
            hydration, "verify", return_value=(["a" * 40], [], None, None)
        ):
            code, output = self.run_main(["--root", "/repo", "--verify-only"])
        self.assertEqual(code, 1)
        self.assertIn("a" * 40, output)

    def test_verify_only_never_fetches(self) -> None:
        """The one assertion a mock can make better than real git can.

        A verification that silently repaired what it was asked to judge would
        pass every adjudication test next door while defeating the gate, and on
        a partial clone the repair is what an ordinary presence probe does by
        default. Watching every argv is how that stays impossible.
        """
        handoff = {
            "entries": [
                {"pulp_paths": [{"repo": "Generous-Corp/pulp", "revision": "a" * 40}]}
            ]
        }
        receipt = {"verification_equivalent_head": "b" * 40}
        calls = []

        def record(argv, **kwargs):
            calls.append((list(argv), kwargs.get("env") or {}))
            return subprocess.CompletedProcess(argv, 0, "", "")

        with (
            mock.patch.object(hydration, "load_object", side_effect=[handoff, receipt]),
            fake_git(record),
        ):
            code, _ = self.run_main(["--root", "/repo", "--verify-only"])

        self.assertEqual(code, 1)  # proves nothing, so it fails closed
        self.assertTrue(calls, "no git was run at all; the assertion below is vacuous")
        for argv, _env in calls:
            self.assertNotIn("fetch", argv)
        object_reads = [
            env for argv, env in calls
            if "cat-file" in argv or "rev-list" in argv or "log" in argv
        ]
        self.assertTrue(object_reads, "no object read was attempted")
        for env in object_reads:
            self.assertEqual(env.get("GIT_NO_LAZY_FETCH"), "1")


if __name__ == "__main__":
    unittest.main(verbosity=2)
