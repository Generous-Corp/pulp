#!/usr/bin/env python3
"""The macOS lane rule: default off, new heads deferred, only the App's label counts."""

from __future__ import annotations

import json
import subprocess
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import macos_pr_lane as lane  # noqa: E402

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import classify_changes  # noqa: E402

APP = lane.APPROVER_LOGIN


def decide(*, gating="true", event_name="pull_request", action="opened",
           label_name="", sender="", labels=(), actor=None, lookups=None,
           base_ref="main", sdk=False):
    def label_actor():
        if lookups is not None:
            lookups.append(1)
        return actor
    return lane.decide(gating=gating, event_name=event_name, action=action,
                       label_name=label_name, sender=sender, labels=list(labels),
                       label_actor=label_actor, base_ref=base_ref,
                       sdk_required=lambda: sdk)[0]


class MacosPrLaneTest(unittest.TestCase):
    def test_gating_off_keeps_every_event_on_the_full_lane(self) -> None:
        for gating in ("", "false", "1", "TRUE"):
            for action in ("opened", "synchronize", "labeled"):
                with self.subTest(gating=gating, action=action):
                    self.assertEqual(decide(gating=gating, action=action), "full")

    def test_only_pull_requests_are_gated(self) -> None:
        for event in ("merge_group", "push", "workflow_dispatch"):
            with self.subTest(event=event):
                self.assertEqual(decide(event_name=event, action="synchronize"), "full")

    def test_a_new_head_is_deferred_even_while_it_carries_the_label(self) -> None:
        lookups = []
        self.assertEqual(decide(action="synchronize", labels=[lane.LABEL], actor=APP,
                                lookups=lookups), "contract")
        self.assertEqual(lookups, [], "synchronize never trusts the label, so never asks")

    def test_a_labeled_event_counts_only_from_the_fleet_app(self) -> None:
        self.assertEqual(decide(action="labeled", label_name=lane.LABEL, sender=APP,
                                labels=[lane.LABEL]), "full")
        for sender in ("a-maintainer", "github-actions[bot]", ""):
            with self.subTest(sender=sender):
                self.assertEqual(decide(action="labeled", label_name=lane.LABEL,
                                        sender=sender, labels=[lane.LABEL]), "contract")

    def test_an_existing_label_counts_only_when_the_app_applied_it_last(self) -> None:
        for action in ("opened", "reopened"):
            with self.subTest(action=action):
                self.assertEqual(decide(action=action, labels=[lane.LABEL], actor=APP), "full")
                self.assertEqual(decide(action=action, labels=[lane.LABEL],
                                        actor="a-maintainer"), "contract")
                # An unreadable timeline is untrusted.
                self.assertEqual(decide(action=action, labels=[lane.LABEL], actor=None),
                                 "contract")

    def test_no_label_is_deferred_without_asking(self) -> None:
        lookups = []
        self.assertEqual(decide(action="opened", labels=["queue-unblock"], actor=APP,
                                lookups=lookups), "contract")
        self.assertEqual(lookups, [])

    def test_merge_queue_mode_puts_every_pull_request_on_the_contract_lane(self) -> None:
        lookups = []
        for action in ("opened", "reopened", "synchronize", "labeled"):
            for labels, actor in (([], None), ([lane.LABEL], APP)):
                with self.subTest(action=action, labels=labels):
                    self.assertEqual(decide(gating=lane.MERGE_QUEUE_MODE, action=action,
                                            label_name=lane.LABEL, sender=APP,
                                            labels=labels, actor=actor,
                                            lookups=lookups), "contract")
        self.assertEqual(lookups, [], "merge-queue mode never reads the label's actor")

    def test_merge_queue_mode_keeps_the_queue_and_dispatch_on_the_full_lane(self) -> None:
        for event in ("merge_group", "push", "workflow_dispatch"):
            with self.subTest(event=event):
                self.assertEqual(decide(gating=lane.MERGE_QUEUE_MODE, event_name=event,
                                        action="synchronize"), "full")

    def test_merge_queue_mode_is_matched_exactly(self) -> None:
        for gating in ("merge_queue", "Merge-Queue", "mq"):
            with self.subTest(gating=gating):
                self.assertEqual(decide(gating=gating, action="synchronize"), "full")

    def test_merge_queue_mode_defers_only_pull_requests_into_main(self) -> None:
        mode = lane.MERGE_QUEUE_MODE
        self.assertEqual(decide(gating=mode, base_ref="main"), "contract")
        for base in ("develop/next", "develop/gpu", "release/1.2", ""):
            with self.subTest(base=base):
                self.assertEqual(decide(gating=mode, base_ref=base), "full")

    def test_merge_queue_mode_keeps_the_sdk_publishing_lane(self) -> None:
        mode = lane.MERGE_QUEUE_MODE
        self.assertEqual(decide(gating=mode, sdk=True), "full")
        self.assertEqual(decide(gating=mode, sdk=None), "full", "an unread file list fails closed")
        self.assertEqual(decide(gating=mode, sdk=False), "contract")

    def test_a_head_builds_the_sdk_only_for_what_a_consumer_tries_early(self) -> None:
        for files in (
            # The GPU-audio provider work: its library and one test registration.
            ["core/gpu_audio/CMakeLists.txt", "core/gpu_audio/src/gpu_stft.cpp",
             "test/cmake/core_runtime_canvas_signal_tests.cmake"],
            ["docs/status/agent-capabilities.json"],
            ["docs/status/agent-capability-handoff.schema.json"],
            ["test/test_agent_capability_compile.cpp"],
            ["tools/scripts/agent_capability_registry.py"],
            ["tools/scripts/test_agent_capability_installed_sdk.py"],
        ):
            with self.subTest(files=files):
                self.assertTrue(lane.sdk_required_from(files))
        self.assertIsNone(lane.sdk_required_from(None))

    def test_other_changes_that_select_the_proof_leave_it_to_the_merge_group(self) -> None:
        """The classifier, which the merge group reads, still selects it for each."""
        for files in (
            ["test/cmake/quality_tests.cmake"],
            ["test/cmake/cli_tests.cmake", "test/test_cli_create_shellout.cpp"],
            ["CMakeLists.txt"],
            ["core/audio/CMakeLists.txt"],
            ["tools/cmake/PulpInstallRules.cmake"],
            ["examples/web-demos/wclap-build/CMakeLists.txt"],
            # A public header's records: none of them is installed.
            [".agents/skills/agent-capabilities/SKILL.md",
             "core/midi/include/pulp/midi/parameter_write.hpp",
             "docs/status/agent-capability-surface/headers/pulp/midi/parameter_write.hpp.json",
             "tools/agent-capabilities/fingerprints/pulp/midi/parameter_write.hpp.json"],
        ):
            with self.subTest(files=files):
                self.assertTrue(
                    classify_changes.agent_capability_installed_sdk_required(files))
                self.assertIs(lane.sdk_required_from(files), False)

    def test_a_head_never_builds_an_sdk_that_would_not_be_published(self) -> None:
        # build.yml publishes only for a change the classifier selects.
        files = ["core/gpu_audio/src/gpu_stft.cpp"]
        self.assertFalse(classify_changes.agent_capability_installed_sdk_required(files))
        self.assertIs(lane.sdk_required_from(files), False)

    def test_a_padded_merge_queue_value_takes_the_full_lane(self) -> None:
        for gating in (" merge-queue", "merge-queue ", "merge-queue\n", "\tmerge-queue"):
            with self.subTest(gating=repr(gating)):
                self.assertEqual(decide(gating=gating, action="synchronize"), "full")

    def test_cli_prints_one_decision(self) -> None:
        proc = subprocess.run(
            [sys.executable, str(Path(lane.__file__)), "--gating", "true",
             "--event-name", "pull_request", "--action", "labeled",
             "--label-name", lane.LABEL, "--sender", APP,
             "--labels-json", json.dumps([lane.LABEL])],
            capture_output=True, text=True, encoding="utf-8", check=True)
        self.assertEqual(json.loads(proc.stdout)["lane"], "full")
        # Malformed labels fall back to none, which defers.
        proc = subprocess.run(
            [sys.executable, str(Path(lane.__file__)), "--gating", "true",
             "--event-name", "pull_request", "--action", "opened", "--labels-json", "{"],
            capture_output=True, text=True, encoding="utf-8", check=True)
        self.assertEqual(json.loads(proc.stdout)["lane"], "contract")


if __name__ == "__main__":
    unittest.main()
