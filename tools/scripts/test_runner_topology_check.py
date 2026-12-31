#!/usr/bin/env python3
"""Unit tests for runner_topology_check.py.

Fixtures mirror the real fleet inventory: three Mac Studios carrying
`pulp-build`/`pulp-build-studio`, an M5 preamble box, an ephemeral Linux
runner, and an ephemeral macOS sanitizer VM. The black-hole cases reproduce
the live routing state in which the macOS overflow lane pointed at
`pulp-build-vm`, a label no runner carried and no job had ever been served on.

No network: every test drives the pure check() over injected state.
"""

from __future__ import annotations

import importlib.util
import copy
import hashlib
import json
import os
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from datetime import datetime, timedelta, timezone
from urllib.parse import quote
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
_spec = importlib.util.spec_from_file_location(
    "runner_topology_check", HERE / "runner_topology_check.py")
gate = importlib.util.module_from_spec(_spec)
sys.modules["runner_topology_check"] = gate
_spec.loader.exec_module(gate)

_lspec = importlib.util.spec_from_file_location(
    "runner_labels", HERE / "runner_labels.py")
labels_mod = importlib.util.module_from_spec(_lspec)
sys.modules["runner_labels"] = labels_mod
_lspec.loader.exec_module(labels_mod)

CI = HERE.parent / "ci"
LAUNCHD = HERE.parent / "launchd"


# ── Fixtures drawn from the real fleet ──────────────────────────────────

STUDIO_LABELS = ["self-hosted", "macOS", "ARM64",
                 "pulp-build", "pulp-build-studio", "pulp-preamble"]

LIVE_RUNNERS = [
    {"name": "pulp-studio-01", "status": "online", "labels": STUDIO_LABELS},
    {"name": "pulp-studio-02", "status": "online", "labels": STUDIO_LABELS},
    {"name": "pulp-studio-03", "status": "online", "labels": STUDIO_LABELS},
    {"name": "pulp-preamble-m5", "status": "online",
     "labels": ["self-hosted", "macOS", "ARM64", "pulp-preamble"]},
    {"name": "linux-ephr-2117-12", "status": "online",
     "labels": ["self-hosted", "ARM64", "Linux",
                "pulp-build-linux", "pulp-host-macstudio"]},
]

STUDIO_LANE = ["self-hosted", "macOS", "ARM64", "pulp-build", "pulp-build-studio"]
VM_LANE = ["self-hosted", "macOS", "ARM64", "pulp-build", "pulp-build-vm"]


def runners(specs=None):
    return gate.parse_runners(list(specs if specs is not None else LIVE_RUNNERS))


def lane(**kw):
    base = dict(variable="PULP_TEST_RUNS_ON_JSON", purpose="test lane",
                expect=STUDIO_LANE, provisioning="persistent",
                severity="required", hosts=[], unset_fallback=None,
                require_explicit_value=False)
    base.update(kw)
    return gate.Lane(**base)


def contract(lanes, unset=(), hosted=("macos-15",), sentinels=("local-only",)):
    return gate.Contract(
        lanes=list(lanes),
        github_hosted_labels=set(hosted),
        sentinels=set(sentinels),
        must_remain_unset=list(unset),
        must_remain_unset_why="paid overflow, off for cost",
        routing_controls={},
        lookback_hours=720,
        runs_per_workflow=20,
    )


class TestRoutingControls(unittest.TestCase):
    def test_exact_control_value_is_enforced(self):
        c = contract([])
        c.routing_controls = {
            "PULP_LOCAL_MAC_RUNNER_LABEL":
                gate.RoutingControl(expect="pulp-gate-fast",
                                    unset_fallback="pulp-gate-fast")
        }
        findings = gate.check(
            c, runners(), {"PULP_LOCAL_MAC_RUNNER_LABEL": "pulp-build-vm"}, [])
        self.assertEqual(kinds(findings), ["control-drift"])

    def test_exact_control_value_passes(self):
        c = contract([])
        c.routing_controls = {
            "PULP_LOCAL_MAC_RUNNER_LABEL":
                gate.RoutingControl(expect="pulp-gate-fast",
                                    unset_fallback="pulp-gate-fast")
        }
        findings = gate.check(
            c, runners(), {"PULP_LOCAL_MAC_RUNNER_LABEL": "pulp-gate-fast"}, [])
        self.assertEqual(findings, [])

    def test_unset_control_uses_the_workflow_fallback(self):
        c = contract([])
        c.routing_controls = {
            "PULP_LOCAL_MAC_RUNNER_LABEL":
                gate.RoutingControl(expect="pulp-gate-fast",
                                    unset_fallback="pulp-gate-fast")
        }
        self.assertEqual(gate.check(c, runners(), {}, []), [])


class TestExplicitLaneValues(unittest.TestCase):
    def test_unset_off_switch_fails_even_with_a_workflow_fallback(self):
        guarded = lane(
            variable="PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON",
            expect="local-only",
            unset_fallback=["macos-15"],
            require_explicit_value=True,
        )
        findings = gate.check(contract([guarded]), runners(), {}, [])
        self.assertEqual(kinds(findings), ["unset"])

    def test_json_quoted_off_switch_is_rejected(self):
        guarded = lane(
            variable="PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON",
            expect="local-only",
            unset_fallback=["macos-15"],
            require_explicit_value=True,
        )
        findings = gate.check(
            contract([guarded]),
            runners(),
            {"PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON": '"local-only"'},
            [],
        )
        self.assertEqual(kinds(findings), ["sentinel-encoding"])

    def test_reenabled_selector_is_still_checked_for_black_holes(self):
        guarded = lane(
            variable="PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON",
            expect="local-only",
            unset_fallback=["macos-15"],
            require_explicit_value=True,
        )
        typo = ["self-hosted", "macOS", "ARM64", "pulp-gate-fasr"]
        findings = gate.check(
            contract([guarded]),
            runners(),
            {"PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON": json.dumps(typo)},
            [],
        )
        self.assertEqual(kinds(findings, gate.ERROR), ["black-hole", "drift"])


def kinds(findings, level=None):
    return sorted(f.kind for f in findings
                  if level is None or f.level == level)


# ── Label matching — GitHub's rule is ALL labels, not any ───────────────


class TestLabelMatching(unittest.TestCase):
    def test_runner_must_carry_every_requested_label(self):
        # pulp-preamble-m5 carries `pulp-preamble` but NOT `pulp-build`, so it
        # cannot serve the build lane even though labels overlap.
        matches = gate.matching_runners(STUDIO_LANE, runners())
        self.assertEqual(
            sorted(r.name for r in matches),
            ["pulp-studio-01", "pulp-studio-02", "pulp-studio-03"])

    def test_extra_runner_labels_do_not_block_a_match(self):
        # Studios carry pulp-preamble on top of the requested set; a superset
        # runner still satisfies a subset request.
        self.assertTrue(gate.matching_runners(
            ["self-hosted", "pulp-build"], runners()))

    def test_one_unowned_label_makes_the_whole_set_unsatisfiable(self):
        self.assertEqual(gate.matching_runners(VM_LANE, runners()), [])


# ── The live bug: a lane routed at a label nothing carries ──────────────


class TestBlackHole(unittest.TestCase):
    def test_persistent_lane_with_no_matching_runner_is_an_error(self):
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect=VM_LANE)])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": json.dumps(VM_LANE)}, [])
        self.assertEqual(kinds(f, gate.ERROR), ["black-hole"])

    def test_reconciled_lane_passes(self):
        # The green half: same check, same fleet, lane pointed at a label the
        # Studios actually carry.
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect=STUDIO_LANE)])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": json.dumps(STUDIO_LANE)}, [])
        self.assertEqual(f, [])

    def test_advisory_lane_black_hole_warns_but_does_not_fail(self):
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect=VM_LANE,
                           severity="advisory")])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": json.dumps(VM_LANE)}, [])
        self.assertEqual(kinds(f, gate.WARN), ["black-hole"])
        self.assertEqual(kinds(f, gate.ERROR), [])


# ── Three states: online, offline, ephemeral-idle ───────────────────────


class TestRunnerStates(unittest.TestCase):
    def test_offline_only_runner_is_degraded_not_a_black_hole(self):
        # An asleep host is a different failure from a label nobody owns:
        # the runner exists and will serve again when it wakes.
        asleep = [{"name": "pulp-m1", "status": "offline", "labels": STUDIO_LABELS}]
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect=STUDIO_LANE)])
        f = gate.check(c, runners(asleep),
                       {"PULP_X_RUNS_ON_JSON": json.dumps(STUDIO_LANE)}, [])
        self.assertEqual(kinds(f, gate.WARN), ["degraded"])
        self.assertEqual(kinds(f, gate.ERROR), [])

    def test_ephemeral_lane_idle_with_service_evidence_is_ok(self):
        # Tart runners register JIT and vanish when idle, so an empty registry
        # proves nothing. Recent service proves the provisioner is alive.
        # This is the release lanes: no runner registered, yet not broken.
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect=VM_LANE,
                           provisioning="ephemeral")])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": json.dumps(VM_LANE)},
                       [set(VM_LANE)])
        self.assertEqual(kinds(f, gate.ERROR), [])
        self.assertEqual(kinds(f, gate.OK), ["ephemeral-idle"])

    def test_ephemeral_lane_without_service_evidence_is_a_black_hole(self):
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect=VM_LANE,
                           provisioning="ephemeral")])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": json.dumps(VM_LANE)},
                       [set(STUDIO_LANE)])
        self.assertEqual(kinds(f, gate.ERROR), ["black-hole"])

    def test_service_evidence_requires_the_exact_label_set(self):
        # A job served on a DIFFERENT lane whose labels happen to be a superset
        # says nothing about whether this lane has a provisioner.
        superset = set(VM_LANE) | {"extra-label"}
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect=VM_LANE,
                           provisioning="ephemeral")])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": json.dumps(VM_LANE)},
                       [superset])
        self.assertEqual(kinds(f, gate.ERROR), ["black-hole"])


# ── Service evidence is scoped and lazy ─────────────────────────────────


class TestServiceEvidence(unittest.TestCase):
    def test_dispatch_only_fetch_filters_for_manual_runs(self):
        with mock.patch.object(gate, "_api", return_value={"workflow_runs": []}) as api:
            gate.fetch_served_label_sets(
                "owner/repo", 720, ["build.yml"], 20, manual_only=True)
        self.assertIn("event=workflow_dispatch", api.call_args.args[0][0])

    def test_automatic_fetch_does_not_filter_event(self):
        with mock.patch.object(gate, "_api", return_value={"workflow_runs": []}) as api:
            gate.fetch_served_label_sets("owner/repo", 720, ["build.yml"], 20)
        self.assertNotIn("event=", api.call_args.args[0][0])

    def test_evidence_is_not_fetched_when_a_live_runner_exists(self):
        # The scan costs API calls. A healthy fleet must not pay for them on
        # every sweep, so the provider is only consulted when a lane has no
        # live runner to point at.
        calls = []

        def provider(lane):
            calls.append(lane.variable)
            return []

        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect=STUDIO_LANE,
                           provisioning="ephemeral")])
        gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": json.dumps(STUDIO_LANE)},
                   provider)
        self.assertEqual(calls, [])

    def test_evidence_is_fetched_only_for_the_lane_that_needs_it(self):
        calls = []

        def provider(lane):
            calls.append(lane.variable)
            return [set(VM_LANE)]

        c = contract([
            lane(variable="PULP_LIVE_RUNS_ON_JSON", expect=STUDIO_LANE,
                 provisioning="ephemeral"),
            lane(variable="PULP_IDLE_RUNS_ON_JSON", expect=VM_LANE,
                 provisioning="ephemeral"),
        ])
        gate.check(c, runners(), {
            "PULP_LIVE_RUNS_ON_JSON": json.dumps(STUDIO_LANE),
            "PULP_IDLE_RUNS_ON_JSON": json.dumps(VM_LANE),
        }, provider)
        self.assertEqual(calls, ["PULP_IDLE_RUNS_ON_JSON"])

    def test_persistent_lane_never_consults_service_history(self):
        # A persistent lane is adjudicated on the registry: if the label is
        # unowned it is a black hole regardless of what once ran.
        def provider(lane):
            raise AssertionError("persistent lanes must not fetch evidence")

        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect=VM_LANE,
                           provisioning="persistent")])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": json.dumps(VM_LANE)},
                       provider)
        self.assertEqual(kinds(f, gate.ERROR), ["black-hole"])


class TestConsumingWorkflows(unittest.TestCase):
    def test_finds_the_workflow_that_references_the_variable(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            (td / "release-cli.yml").write_text(
                "runs-on: ${{ fromJSON(vars.PULP_RELEASE_MACOS_RUNS_ON_JSON) }}")
            (td / "unrelated.yml").write_text("runs-on: ubuntu-latest")
            self.assertEqual(
                gate.find_consuming_workflows(
                    "PULP_RELEASE_MACOS_RUNS_ON_JSON", td),
                ["release-cli.yml"])

    def test_a_variable_no_workflow_consumes_has_no_consumers(self):
        with tempfile.TemporaryDirectory() as td:
            self.assertEqual(
                gate.find_consuming_workflows("PULP_UNUSED_RUNS_ON_JSON", Path(td)),
                [])

    def test_missing_workflow_dir_is_not_a_crash(self):
        self.assertEqual(
            gate.find_consuming_workflows("PULP_X", Path("/nonexistent/xyz")), [])

    def test_real_release_lane_resolves_to_a_real_workflow(self):
        # Guards the derivation against a rename: if the release lane stops
        # resolving to a consuming workflow, its evidence scan silently returns
        # nothing and the lane gets condemned as a black hole.
        wf = HERE.parent.parent / ".github" / "workflows"
        self.assertTrue(
            gate.find_consuming_workflows("PULP_RELEASE_MACOS_RUNS_ON_JSON", wf))


# ── Drift: the variable must match the reviewed contract ────────────────


class TestDrift(unittest.TestCase):
    def test_variable_edited_away_from_contract_is_drift(self):
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect=STUDIO_LANE)])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": json.dumps(VM_LANE)}, [])
        self.assertIn("drift", kinds(f, gate.ERROR))

    def test_drift_is_adjudicated_against_the_live_value(self):
        # Contract says a good lane, someone edited the var to a dead label.
        # Both must surface: the drift AND the black hole the drift created --
        # reporting only the drift would understate a live outage.
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect=STUDIO_LANE)])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": json.dumps(VM_LANE)}, [])
        self.assertEqual(kinds(f, gate.ERROR), ["black-hole", "drift"])

    def test_malformed_json_is_caught_before_dispatch(self):
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON")])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": "[not json"}, [])
        self.assertEqual(kinds(f, gate.ERROR), ["malformed"])

    def test_a_declared_sentinel_is_off_not_malformed(self):
        # A sentinel is a bare word by design, so it cannot parse as JSON. The
        # live `PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON=local-only` — the
        # documented off switch — was therefore reported as an ERROR claiming
        # `fromJSON()` would fail at dispatch. A standing error for an intended
        # state is worse than no check: it teaches readers to skim the report,
        # which is where the real drift hides.
        c = contract([
            lane(variable="PULP_X_RUNS_ON_JSON", expect="local-only")
        ])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": "local-only"}, [])
        self.assertEqual(kinds(f, gate.ERROR), [])

    def test_sentinel_must_match_the_lane_contract(self):
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON")])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": "local-only"}, [])
        self.assertEqual(kinds(f, gate.ERROR), ["drift"])

    def test_an_undeclared_bare_word_is_still_malformed(self):
        # The escape must be the contract's declared vocabulary, not "any
        # unparseable string" — otherwise a typo'd label set becomes silent.
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON")], sentinels=())
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": "local-only"}, [])
        self.assertEqual(kinds(f, gate.ERROR), ["malformed"])


# ── GitHub-hosted lanes are allowlisted, not guessed ────────────────────


class TestGithubHosted(unittest.TestCase):
    def test_known_hosted_image_passes(self):
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect="macos-15",
                           provisioning="github-hosted", severity="advisory")])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": '"macos-15"'}, [])
        self.assertEqual(f, [])

    def test_typo_in_a_hosted_image_is_not_waved_through(self):
        # The whole point of the allowlist: "macos-15x" has no self-hosted
        # label, so a heuristic would call it hosted and let it queue forever.
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect="macos-15x",
                           provisioning="github-hosted", severity="advisory")])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": '"macos-15x"'}, [])
        self.assertEqual(kinds(f, gate.ERROR), ["hosted-unknown"])

    def test_hosted_lane_is_not_measured_against_self_hosted_runners(self):
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect="macos-15",
                           provisioning="github-hosted", severity="advisory")])
        f = gate.check(c, runners([]), {"PULP_X_RUNS_ON_JSON": '"macos-15"'}, [])
        self.assertEqual(f, [])

    def test_single_element_hosted_array_is_legal(self):
        # `runs-on: [macos-15]` is as valid as `runs-on: macos-15`. Treating
        # only the scalar form as hosted would fail a working lane.
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect=["macos-15"],
                           provisioning="github-hosted", severity="required")])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": '["macos-15"]'}, [])
        self.assertEqual(f, [])

    def test_typo_inside_a_hosted_array_is_caught(self):
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect=["macos-15x"],
                           provisioning="github-hosted", severity="required")])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": '["macos-15x"]'}, [])
        self.assertEqual(kinds(f, gate.ERROR), ["hosted-unknown"])


# ── Unset is not automatically broken ───────────────────────────────────


class TestUnsetFallback(unittest.TestCase):
    def test_unset_lane_with_a_workflow_fallback_routes_to_the_fallback(self):
        # GitHub treats unset and empty identically, so a workflow's
        # `${{ vars.X || '["macos-15"]' }}` still routes. Unset is a working
        # state, not an outage.
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON",
                           unset_fallback=["macos-15"],
                           provisioning="github-hosted")])
        self.assertEqual(gate.check(c, runners(), {}, []), [])

    def test_a_fallback_pointing_at_a_dead_label_is_still_a_black_hole(self):
        # The fallback is what actually runs jobs when the variable is unset,
        # so it gets adjudicated like any other target.
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON",
                           unset_fallback=VM_LANE)])
        f = gate.check(c, runners(), {}, [])
        self.assertEqual(kinds(f, gate.ERROR), ["black-hole"])

    def test_unset_with_no_fallback_is_an_error(self):
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON")])
        f = gate.check(c, runners(), {}, [])
        self.assertEqual(kinds(f, gate.ERROR), ["unset"])

    def test_off_switch_sentinel_is_not_a_routing_target(self):
        # `local-only` disables overflow; it is not a label to match runners on.
        c = contract([lane(variable="PULP_X_RUNS_ON_JSON", expect="local-only")])
        f = gate.check(c, runners(), {"PULP_X_RUNS_ON_JSON": "local-only"}, [])
        self.assertEqual(f, [])


# ── Guards around the contract itself ───────────────────────────────────


class TestContractGuards(unittest.TestCase):
    def test_undeclared_routing_variable_is_an_error(self):
        c = contract([])
        f = gate.check(c, runners(), {"PULP_NEW_RUNS_ON_JSON": '["self-hosted"]'}, [])
        self.assertEqual(kinds(f, gate.ERROR), ["undeclared"])

    def test_non_routing_variables_are_ignored(self):
        c = contract([])
        f = gate.check(c, runners(), {"PULP_LOCAL_MAC_OVERFLOW_THRESHOLD": "3"}, [])
        self.assertEqual(f, [])

    def test_paid_overflow_variable_must_stay_unset(self):
        c = contract([], unset=["PULP_NAMESPACE_BUILD_MACOS_RUNS_ON_JSON"])
        f = gate.check(c, runners(),
                       {"PULP_NAMESPACE_BUILD_MACOS_RUNS_ON_JSON": '"ns-macos"'}, [])
        self.assertEqual(kinds(f, gate.ERROR), ["must-unset"])

    def test_unset_paid_overflow_variable_is_silent(self):
        c = contract([], unset=["PULP_NAMESPACE_BUILD_MACOS_RUNS_ON_JSON"])
        self.assertEqual(gate.check(c, runners(), {}, []), [])


# ── The shipped contract must itself be valid ───────────────────────────


class TestShippedContract(unittest.TestCase):
    def setUp(self):
        self.c = gate.load_contract(HERE / "runner_topology.json")

    def test_shipped_contract_parses(self):
        self.assertTrue(self.c.lanes)

    def test_every_lane_declares_a_known_provisioning_kind(self):
        for ln in self.c.lanes:
            self.assertIn(ln.provisioning,
                          {"persistent", "ephemeral", "github-hosted"},
                          f"{ln.variable} has an unknown provisioning kind")

    def test_every_lane_declares_a_known_severity(self):
        for ln in self.c.lanes:
            self.assertIn(ln.severity, {"required", "advisory"},
                          f"{ln.variable} has an unknown severity")

    def test_dispatch_only_lane_without_recent_service_is_unverified(self):
        lane = gate.Lane(
            variable="TEST_DISPATCH_ONLY",
            purpose="manual test lane",
            expect=["self-hosted", "Linux", "X64", "manual"],
            provisioning="ephemeral",
            severity="advisory",
            dispatch_only=True,
        )
        findings = gate.check(
            contract([lane]),
            [],
            {"TEST_DISPATCH_ONLY": json.dumps(lane.expect)},
            [],
        )
        self.assertEqual([f.kind for f in findings], ["dispatch-only-unverified"])
        self.assertEqual([f.level for f in findings], [gate.WARN])

    def test_dispatch_only_lane_accepts_matching_manual_service(self):
        lane = gate.Lane(
            variable="TEST_DISPATCH_ONLY",
            purpose="manual test lane",
            expect=["self-hosted", "Linux", "X64", "manual"],
            provisioning="ephemeral",
            severity="advisory",
            dispatch_only=True,
        )
        findings = gate.check(
            contract([lane]),
            [],
            {"TEST_DISPATCH_ONLY": json.dumps(lane.expect)},
            [set(lane.expect)],
        )
        self.assertEqual([f.kind for f in findings], ["dispatch-only-idle"])
        self.assertEqual([f.level for f in findings], [gate.OK])

    def test_self_hosted_lanes_are_not_declared_github_hosted(self):
        for ln in self.c.lanes:
            if ln.is_self_hosted:
                self.assertNotEqual(ln.provisioning, "github-hosted",
                                    f"{ln.variable} carries the self-hosted label")

    def test_lane_variables_are_unique(self):
        names = [ln.variable for ln in self.c.lanes]
        self.assertEqual(len(names), len(set(names)))

    def test_required_macos_gate_is_declared_required(self):
        # Regression guard: every merge depends on this lane resolving, so it
        # must never be quietly demoted to advisory.
        gate_lane = next(ln for ln in self.c.lanes
                         if ln.variable == "PULP_LOCAL_MACOS_RUNS_ON_JSON")
        self.assertEqual(gate_lane.severity, "required")
        # Ephemeral, not persistent. The gate runs on clean-per-job tartci VMs
        # precisely so it cannot inherit a warm build dir from another branch —
        # the reuse behind the 2026-06-07 SEGFAULT cluster, which `clean: false`
        # on self-hosted makes the default for a persistent runner. Routing this
        # lane back to the persistent Studios would reopen that class, so the
        # assertion is on the property that protects the gate, not on whatever
        # it happened to be provisioned by when this test was written.
        self.assertEqual(gate_lane.provisioning, "ephemeral")
        self.assertIn("pulp-build-vm", gate_lane.expect)
        self.assertIn("pulp-build-pr-head", gate_lane.expect)
        self.assertNotIn("pulp-build-studio", gate_lane.expect)

    def test_vellum_trusted_lane_preserves_hosted_fallback(self):
        lane = next(
            ln
            for ln in self.c.lanes
            if ln.variable == "PULP_VELLUM_TRUSTED_RUNS_ON_JSON"
        )
        self.assertEqual(lane.severity, "required")
        self.assertEqual(lane.provisioning, "ephemeral")
        self.assertEqual(lane.unset_fallback, "ubuntu-latest")
        self.assertEqual(
            lane.expect,
            [
                "self-hosted",
                "Linux",
                "X64",
                "pulp-build-linux-x64",
                "pulp-host-macpro",
            ],
        )
        raw_contract = json.loads((HERE / "runner_topology.json").read_text())
        raw_lane = next(
            item
            for item in raw_contract["lanes"]
            if item["variable"] == "PULP_VELLUM_TRUSTED_RUNS_ON_JSON"
        )
        self.assertTrue(raw_lane["trusted_workflow_only"])

    def test_namespace_paid_overflow_is_contracted_unset(self):
        self.assertIn("PULP_NAMESPACE_BUILD_MACOS_RUNS_ON_JSON",
                      self.c.must_remain_unset)


class TestEventClassV2Evidence(unittest.TestCase):
    def setUp(self):
        self.c = gate.load_contract(HERE / "runner_topology.json")
        self.profile_path = Path("profiles/m3-macos-fleet.toml")
        self.profile = {
            "schema": 1,
            "name": "m3-macos-fleet",
            "host": {
                "id": "studio",
                "tart_home": "/fixture/authoritative-vm-store",
            },
            "lane": [{
                "id": "pulp-gate",
                "repo": "Generous-Corp/pulp",
                "runner_group_id": 1,
                "assignment_mode": "event-class-v2",
                "assignment_omit_labels": ["pulp-gate-fast"],
                "supervisors": 2,
                "vm_cores": 12,
                "min_queued_age_seconds": 0,
                "labels": [
                    "self-hosted", "macOS", "ARM64", "pulp-build",
                    "pulp-build-vm",
                ],
                "tier": [
                    {
                        "label": "pulp-build-merge-group",
                        "workflow": "Build and Test",
                        "runner_group_id": 1,
                    },
                    {
                        "label": "pulp-build-pr-head",
                        "workflow": "Build and Test",
                        "runner_group_id": 1,
                    },
                ],
            }],
        }
        self.manifest = {
            "schema": 1,
            "dynamic_selector": {
                "base_labels": [
                    "self-hosted", "macOS", "ARM64", "pulp-build",
                    "pulp-build-vm", "pulp-build-pr-head",
                ],
                "event_labels": {
                    "merge_group": "pulp-build-merge-group",
                    "pull_request": "pulp-build-pr-head",
                },
                "legacy_label_removed_before_dispatch": "pulp-gate-fast",
            },
            "hosts": {
                "m3": {
                    "host_id": "studio",
                    "tart_home": "/fixture/authoritative-vm-store",
                    "supervisors": 2,
                    "vm_cores": 12,
                    "min_queued_age_seconds": 0,
                },
            },
            "lease_priority": {"merge_group": 110, "pull_request": 100},
            "pulp_lane": {
                "assignment_mode": "event-class-v2",
                "base_labels": [
                    "self-hosted", "macOS", "ARM64", "pulp-build",
                    "pulp-build-vm",
                ],
                "omit_labels": ["pulp-gate-fast"],
                "repo": "Generous-Corp/pulp",
                "runner_group_id": 1,
                "tiers": copy.deepcopy(self.profile["lane"][0]["tier"]),
            },
            "source_paths": {
                "pulp_topology": "tools/scripts/runner_topology.json",
                "tartci_profiles": ["profiles/m3-macos-fleet.toml"],
            },
        }

    def test_shipped_contract_models_m3_serving_both_classes(self):
        spec = self.c.event_class_v2
        self.assertIsNotNone(spec)
        self.assertEqual(spec["assignment_mode"], "event-class-v2")
        self.assertEqual(
            [(row["label"], row["lease_priority"]) for row in spec["classes"]],
            [("pulp-build-merge-group", 110), ("pulp-build-pr-head", 100)],
        )
        self.assertEqual(
            [row["name"] for row in spec["profiles"]], ["m3-macos-fleet"])

    def test_malformed_event_contract_is_typed_drift_not_a_crash(self):
        contract = copy.deepcopy(self.c)
        contract.event_class_v2 = []
        findings = gate.check_event_class_evidence(contract)
        self.assertEqual(kinds(findings), ["event-class-contract"])

        contract = copy.deepcopy(self.c)
        contract.event_class_v2["classes"] = 7
        findings = gate.check_event_class_evidence(contract)
        self.assertEqual(kinds(findings), ["event-class-contract"])

        contract = copy.deepcopy(self.c)
        contract.event_class_v2["profiles"] = [{"name": []}]
        findings = gate.check_event_class_evidence(contract)
        self.assertEqual(kinds(findings), ["event-class-contract"])

        contract = copy.deepcopy(self.c)
        contract.event_class_v2["classes"].pop()
        findings = gate.check_event_class_evidence(contract)
        self.assertEqual(kinds(findings), ["event-class-contract"])

        contract = copy.deepcopy(self.c)
        duplicate = copy.deepcopy(contract.event_class_v2["classes"][0])
        duplicate["label"] = "duplicate-merge-group"
        contract.event_class_v2["classes"].append(duplicate)
        findings = gate.check_event_class_evidence(contract)
        self.assertEqual(kinds(findings), ["event-class-contract"])

        contract = copy.deepcopy(self.c)
        contract.event_class_v2["assignment_mode"] = "typo"
        findings = gate.check_event_class_evidence(contract)
        self.assertEqual(kinds(findings), ["event-class-contract"])

    def test_matching_profile_and_source_manifest_are_clean(self):
        findings = gate.check_event_class_evidence(
            self.c,
            [(self.profile_path, self.profile)],
            source_manifest=(Path("fleet/local-macos-desired.json"), self.manifest),
        )
        self.assertEqual(findings, [])

    def test_profile_missing_pr_head_tier_is_drift(self):
        profile = copy.deepcopy(self.profile)
        profile["lane"][0]["tier"].pop()
        findings = gate.check_event_class_evidence(
            self.c, [(self.profile_path, profile)])
        self.assertEqual(kinds(findings), ["profile-contract-drift"])
        self.assertIn("tiers", findings[0].detail)

    def test_profile_fixed_priority_is_drift(self):
        profile = copy.deepcopy(self.profile)
        profile["lane"][0]["priority"] = "gate"
        findings = gate.check_event_class_evidence(
            self.c, [(self.profile_path, profile)])
        self.assertEqual(kinds(findings), ["profile-contract-drift"])
        self.assertIn("fixed lane priority", findings[0].detail)

    def test_structurally_invalid_tier_is_drift_not_a_crash(self):
        profile = copy.deepcopy(self.profile)
        profile["lane"][0]["tier"] = 7
        findings = gate.check_event_class_evidence(
            self.c, [(self.profile_path, profile)])
        self.assertEqual(kinds(findings), ["profile-contract-drift"])
        self.assertIn("tiers", findings[0].detail)

    def test_boolean_numeric_fields_are_typed_drift(self):
        profile = copy.deepcopy(self.profile)
        profile["schema"] = True
        profile["lane"][0]["runner_group_id"] = True
        profile["lane"][0]["tier"][0]["runner_group_id"] = True
        findings = gate.check_event_class_evidence(
            self.c, [(self.profile_path, profile)])
        self.assertEqual(kinds(findings), ["profile-contract-drift"])
        self.assertIn("schema", findings[0].detail)
        self.assertIn("runner_group_id", findings[0].detail)

        manifest = copy.deepcopy(self.manifest)
        manifest["schema"] = True
        manifest["pulp_lane"]["runner_group_id"] = True
        findings = gate.check_event_class_evidence(
            self.c,
            source_manifest=(Path("fleet/local-macos-desired.json"), manifest),
        )
        self.assertEqual(kinds(findings), ["source-manifest-drift"])
        self.assertIn("schema", findings[0].detail)
        self.assertIn("runner_group_id", findings[0].detail)

    def test_non_string_profile_name_is_drift_not_a_crash(self):
        profile = copy.deepcopy(self.profile)
        profile["name"] = ["m3-macos-fleet"]
        findings = gate.check_event_class_evidence(
            self.c, [(self.profile_path, profile)])
        self.assertEqual(kinds(findings), ["profile-contract-drift"])
        self.assertIn("profile declaration", findings[0].detail)

    def test_profile_requires_concrete_host_and_tart_home(self):
        profile = copy.deepcopy(self.profile)
        profile.pop("host")
        findings = gate.check_event_class_evidence(
            self.c, [(self.profile_path, profile)])
        self.assertEqual(kinds(findings), ["profile-contract-drift"])
        self.assertIn("host.id", findings[0].detail)
        self.assertIn("host.tart_home", findings[0].detail)

    def test_loaded_receipt_digest_must_match_source_profile(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "profiles" / "m3-macos-fleet.toml"
            path.parent.mkdir()
            path.write_text("name = 'm3-macos-fleet'\n")
            receipt = {
                "schema": 2,
                "profile": "m3-macos-fleet",
                "config_path": "/fixture/.config/tartci/macos-fleet-profile.toml",
                "config_sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            }
            clean = gate.check_event_class_evidence(
                self.c, [(path, self.profile)], [(Path("receipt.json"), receipt)])
            self.assertEqual(clean, [])
            stale = {**receipt, "schema": 1}
            stale_findings = gate.check_event_class_evidence(
                self.c, [(path, self.profile)], [(Path("receipt.json"), stale)])
            self.assertEqual(kinds(stale_findings), ["profile-receipt-drift"])
            receipt["config_sha256"] = "0" * 64
            drift = gate.check_event_class_evidence(
                self.c, [(path, self.profile)], [(Path("receipt.json"), receipt)])
        self.assertEqual(kinds(drift), ["profile-receipt-drift"])

    def test_profile_fixture_must_match_declared_source_suffix(self):
        findings = gate.check_event_class_evidence(
            self.c,
            [(Path("elsewhere/m3-macos-fleet.toml"), self.profile)],
        )
        self.assertEqual(kinds(findings), ["profile-contract-drift"])
        self.assertIn("source_path", findings[0].detail)

    def test_parseable_malformed_manifest_is_typed_drift(self):
        manifest = copy.deepcopy(self.manifest)
        manifest["dynamic_selector"] = 7
        manifest["source_paths"] = 9
        manifest["hosts"]["m3"] = 7
        findings = gate.check_event_class_evidence(
            self.c,
            [(self.profile_path, self.profile)],
            source_manifest=(Path("fleet/local-macos-desired.json"), manifest),
        )
        self.assertEqual(kinds(findings), ["source-manifest-drift"])
        self.assertIn("dynamic_selector", findings[0].detail)
        self.assertIn("source_paths", findings[0].detail)
        self.assertIn("hosts.m3", findings[0].detail)

    def test_malformed_hosts_is_drift_without_a_profile_fixture(self):
        manifest = copy.deepcopy(self.manifest)
        manifest["hosts"] = 7
        findings = gate.check_event_class_evidence(
            self.c,
            source_manifest=(Path("fleet/local-macos-desired.json"), manifest),
        )
        self.assertEqual(kinds(findings), ["source-manifest-drift"])
        self.assertIn("hosts", findings[0].detail)

    def test_manifest_tart_home_must_match_profile(self):
        manifest = copy.deepcopy(self.manifest)
        manifest["hosts"]["m3"]["tart_home"] = "/wrong/default/store"
        findings = gate.check_event_class_evidence(
            self.c,
            [(self.profile_path, self.profile)],
            source_manifest=(Path("fleet/local-macos-desired.json"), manifest),
        )
        self.assertEqual(kinds(findings), ["source-manifest-drift"])
        self.assertIn("tart_home", findings[0].detail)

    def test_manifest_must_declare_topology_profile_and_host_sources(self):
        manifest = copy.deepcopy(self.manifest)
        manifest["source_paths"].pop("pulp_topology")
        manifest["source_paths"]["tartci_profiles"] = []
        manifest["hosts"] = {}
        findings = gate.check_event_class_evidence(
            self.c,
            source_manifest=(Path("fleet/local-macos-desired.json"), manifest),
        )
        self.assertEqual(kinds(findings), ["source-manifest-drift"])
        self.assertIn("pulp_topology", findings[0].detail)
        self.assertIn("tartci_profiles", findings[0].detail)
        self.assertIn("hosts.m3", findings[0].detail)

    def test_manifest_priority_must_match_provider_code_contract(self):
        manifest = copy.deepcopy(self.manifest)
        manifest["lease_priority"]["merge_group"] = 100
        findings = gate.check_event_class_evidence(
            self.c,
            [(self.profile_path, self.profile)],
            source_manifest=(Path("fleet/local-macos-desired.json"), manifest),
        )
        self.assertEqual(kinds(findings), ["source-manifest-drift"])
        self.assertIn("lease_priority", findings[0].detail)


# ── Supervisors must register a label set something can select ──────────
#
# The lane checker above reconciles the ROUTING side: a repo variable pointed at
# labels nothing carries. This half covers the PROVISIONING side, which fails
# the same way and is even quieter. A supervisor that registers a label set no
# lane requests produces a runner that is online, idle, and unselectable — the
# operator reads "3 runners free" while jobs queue against a lane none of them
# can serve, and no runner log, job, or API response says otherwise.


def _supervisor_default_labels(script: Path) -> list[str]:
    """The label set the script registers when nothing overrides it."""
    m = re.search(r'^LABELS="\$\{PULP_RUNNER_LABELS:-([^}"]+)\}"',
                  script.read_text(), re.M)
    assert m, f"no LABELS default found in {script}"
    return [x.strip() for x in m.group(1).split(",") if x.strip()]


def _plist_invocation(template: Path) -> list[str]:
    """ProgramArguments from a launchd template (placeholders left intact)."""
    return plistlib.loads(template.read_bytes())["ProgramArguments"]


def _flag(argv: list[str], name: str) -> str | None:
    return argv[argv.index(name) + 1] if name in argv else None


SUPERVISORS = {
    "linux": (CI / "tart-runner-linux.sh",
              LAUNCHD / "pulp-tart-runner-linux.plist.template"),
    "windows": (CI / "qemu-runner-windows.sh",
                LAUNCHD / "pulp-qemu-runner-windows.plist.template"),
}

# Supervisors that are not launchd-managed Tart/QEMU on an Apple-Silicon Mac.
# These register their own label sets, so they need the same "can anything
# actually pick this runner?" guard the launchd pair gets above — just reached
# differently, since there is no plist to read the invocation out of.
OTHER_SUPERVISORS = {
    "proxmox-systemd": CI / "proxmox-ephemeral-runner-linux.sh",
    "proxmox-windows-systemd": CI / "proxmox-ephemeral-runner-windows.sh",
    "native-intel-launchd": CI / "native-intel-runner.sh",
}


def _supervisor_label_sets(script: Path) -> list[list[str]]:
    """The statically declared label sets a non-Tart supervisor registers."""
    text = script.read_text()
    assignments = []
    for lineno, line in enumerate(text.splitlines(), 1):
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        assignment = re.fullmatch(r'LABELS=(.+)', stripped)
        if assignment:
            assignments.append(assignment.group(1))
            continue
        # Every direct use must be a read expansion. This rejects all other
        # shell mutation forms (+=, export/readonly/declare, unset, read,
        # printf -v, array assignment, and direct eval) instead of silently
        # omitting a runtime registration mode from the topology proof.
        without_reads = re.sub(r'\$(?:\{LABELS\}|LABELS\b)', "", stripped)
        assert not re.search(r'\bLABELS\b', without_reads), (
            f"unmodeled LABELS mutation or use in {script}:{lineno}: {stripped}")
    assert assignments, f"no LABELS assignment found in {script}"
    m = re.fullmatch(r'"([^"$]+)"', assignments[0])
    if m is None:
        m = re.fullmatch(r'"\$\{[^:}]+:-([^}"]+)\}"', assignments[0])
    assert m, f"no LABELS assignment found in {script}"
    base = [x.strip() for x in m.group(1).split(",") if x.strip()]
    label_sets = [base]
    if len(assignments) > 1:
        assert len(assignments) == 2, (
            f"unmodeled LABELS control flow in {script}: {assignments}")
        append = re.fullmatch(r'"\$\{LABELS\},([^"$]+)"', assignments[1])
        assert append, (
            f"unmodeled LABELS mutation in {script}: LABELS={assignments[1]}")
        group_guard = 'if [ -n "$RUNNER_GROUP_ID" ]; then'
        guard_start = text.find(group_guard)
        guard_end = text.find("\nfi", guard_start)
        append_at = text.find(f"LABELS={assignments[1]}")
        assert guard_start >= 0 and guard_start < append_at < guard_end, (
            f"automatic LABELS append escapes nonempty RUNNER_GROUP_ID branch in {script}")
        suffix = [x.strip() for x in append.group(1).split(",") if x.strip()]
        label_sets.append(base + suffix)
    return label_sets


class TestSupervisorLabelSetExtraction(unittest.TestCase):
    def _extract(self, text: str) -> list[list[str]]:
        with tempfile.TemporaryDirectory() as td:
            script = Path(td) / "supervisor.sh"
            script.write_text(text)
            return _supervisor_label_sets(script)

    def test_conditional_append_exposes_both_registration_modes(self):
        self.assertEqual(
            self._extract(
                'LABELS="base,host"\n'
                'if [ -n "$RUNNER_GROUP_ID" ]; then\n'
                '  LABELS="${LABELS},auto"\n'
                'fi\n'
            ),
            [["base", "host"], ["base", "host", "auto"]],
        )

    def test_unrecognized_label_mutation_fails_closed(self):
        with self.assertRaisesRegex(AssertionError, "unmodeled LABELS mutation"):
            self._extract('LABELS="base,host"\nLABELS="$LABELS,auto"\n')

    def test_compound_assignment_fails_closed(self):
        with self.assertRaisesRegex(AssertionError, "unmodeled LABELS mutation"):
            self._extract('LABELS="base,host"\nLABELS+=",auto"\n')

    def test_shell_builtin_mutation_fails_closed(self):
        for mutation in ('export LABELS="other"', 'unset LABELS',
                         'printf -v LABELS %s other'):
            with self.subTest(mutation=mutation):
                with self.assertRaisesRegex(
                        AssertionError, "unmodeled LABELS mutation"):
                    self._extract(f'LABELS="base,host"\n{mutation}\n')

    def test_multiple_appends_fail_closed(self):
        with self.assertRaisesRegex(AssertionError, "unmodeled LABELS control flow"):
            self._extract(
                'LABELS="base"\n'
                'if [ -n "$RUNNER_GROUP_ID" ]; then\n'
                '  LABELS="${LABELS},trusted"\n'
                '  LABELS="${LABELS},isolated"\n'
                'fi\n'
            )

    def test_unconditional_automatic_append_fails_closed(self):
        with self.assertRaisesRegex(AssertionError, "escapes nonempty RUNNER_GROUP_ID"):
            self._extract('LABELS="base"\nLABELS="${LABELS},auto"\n')

    def test_inverted_automatic_append_guard_fails_closed(self):
        with self.assertRaisesRegex(AssertionError, "escapes nonempty RUNNER_GROUP_ID"):
            self._extract(
                'LABELS="base"\n'
                'if [ -z "$RUNNER_GROUP_ID" ]; then\n'
                '  LABELS="${LABELS},auto"\n'
                'fi\n'
            )


class TestNonLaunchdSupervisorsCanRouteTheirHosts(unittest.TestCase):
    """A host served by something other than Tart/QEMU still has to be routable.

    Exempting such a lane from the launchd supervisors' derive-path check (they
    register ARM64 because they run on Apple Silicon; this host is x86_64) would
    otherwise leave it with no guard at all — which is the failure mode being
    guarded against: a runner that registers labels no lane selects looks
    healthy, is never picked, and GitHub reports no error.
    """

    def setUp(self):
        self.lanes = labels_mod.load_lanes(HERE / "runner_topology.json")

    def _declared(self):
        return [(labels_mod.lane_supervisor(ln), ln) for ln in self.lanes
                if labels_mod.lane_supervisor(ln) != labels_mod.DEFAULT_SUPERVISOR]

    def test_every_named_supervisor_ships_a_provisioner(self):
        for name, lane in self._declared():
            with self.subTest(variable=lane["variable"], supervisor=name):
                self.assertIn(
                    name, OTHER_SUPERVISORS,
                    f"{lane['variable']} names supervisor {name!r}, which maps "
                    f"to no provisioning script in this repo")
                self.assertTrue(
                    OTHER_SUPERVISORS[name].is_file(),
                    f"{OTHER_SUPERVISORS[name]} is missing — the fleet would be "
                    f"provisioned by a script nobody reviews")

    def test_supervisor_registers_labels_its_lane_selects(self):
        # THE REGRESSION this mirrors: labels that drift from the lane. The
        # script is what actually runs `config.sh --labels`, so if its set stops
        # satisfying the lane, jobs queue against a runner that can never win.
        for name, lane in self._declared():
            script = OTHER_SUPERVISORS.get(name)
            if script is None or not script.is_file():
                continue  # reported by the test above
            with self.subTest(variable=lane["variable"], supervisor=name):
                label_sets = _supervisor_label_sets(script)
                self.assertTrue(
                    all(labels_mod.selecting_lanes(labels, self.lanes)
                        for labels in label_sets),
                    f"{script.name} registers {label_sets}, including a set no lane selects")
                expected = [x.casefold() for x in lane["expect"]]
                actual = [[x.casefold() for x in labels] for labels in label_sets]
                self.assertIn(
                    expected,
                    actual,
                    f"{script.name} and {lane['variable']} disagree on labels")


class TestSupervisorLabelsAreSelectable(unittest.TestCase):
    """Drives the real shipped artifacts: the supervisor scripts, their launchd
    templates, and the routing contract. No network, no host dependency — the
    Shipyard tag probe is stubbed, because whether THIS machine happens to
    answer must not change the verdict."""

    def setUp(self):
        self.lanes = labels_mod.load_lanes(HERE / "runner_topology.json")

    def _platform_lanes(self, platform):
        return labels_mod.lanes_for(platform, self.lanes)

    def _tags(self, platform, supervisor=labels_mod.DEFAULT_SUPERVISOR):
        # Only the hosts THIS supervisor provisions. Both supervisors below are
        # launchd-managed and run on Apple Silicon, so they register ARM64
        # runners; a lane served by something else (the x86_64 Proxmox host) is
        # not theirs to route and asserting otherwise tests a claim nobody made.
        known = labels_mod.known_host_labels(
            self._platform_lanes(platform), supervisor)
        return sorted(h[len(labels_mod.HOST_PREFIX):] for h in known)

    def _resolve(self, platform, labels, tag, shipyard=None):
        lanes = self._platform_lanes(platform)
        resolved, note = labels_mod.resolve(
            platform, labels, tag, lanes, probe_shipyard=lambda: shipyard)
        return labels_mod.selecting_lanes(resolved, lanes), resolved, note

    def test_every_declared_host_tag_yields_a_selectable_runner(self):
        # The derive path: naming the machine is enough to make the shipped
        # default routable, on every machine the contract declares.
        for platform, (script, _) in SUPERVISORS.items():
            defaults = _supervisor_default_labels(script)
            for tag in self._tags(platform):
                with self.subTest(platform=platform, tag=tag):
                    sel, resolved, note = self._resolve(platform, defaults, tag)
                    self.assertTrue(sel, f"{resolved} selectable by nothing ({note})")

    def test_launchd_invocation_is_selectable_on_every_declared_host(self):
        # THE REGRESSION. The launchd template is what actually runs on the
        # fleet, so a template that hardcodes a host-label-less `--labels` (or
        # forgets to declare the host at all) is the live bug regardless of what
        # the script's own default says.
        for platform, (script, template) in SUPERVISORS.items():
            argv = _plist_invocation(template)
            labels = _flag(argv, "--labels")
            labels = ([x.strip() for x in labels.split(",") if x.strip()]
                      if labels else _supervisor_default_labels(script))
            declared = _flag(argv, "--host-tag")
            self.assertIsNotNone(
                declared,
                f"{template.name} never declares --host-tag, so the runner it "
                f"registers carries no pulp-host-* label and no lane can pick it")
            for tag in self._tags(platform):
                # The template ships a placeholder the operator substitutes;
                # every declared machine must be a working substitution.
                tag = tag if declared.startswith("$") else declared
                with self.subTest(platform=platform, tag=tag):
                    sel, resolved, note = self._resolve(platform, labels, tag)
                    self.assertTrue(sel, f"{resolved} selectable by nothing ({note})")

    def test_undetermined_host_is_refused_rather_than_registered(self):
        # Fail closed. A runner that looks healthy and can never be picked is
        # worse than one that refused to start and said why.
        for platform, (script, _) in SUPERVISORS.items():
            with self.subTest(platform=platform):
                sel, _, _ = self._resolve(
                    platform, _supervisor_default_labels(script), None)
                self.assertFalse(sel)

    def test_shipyard_tag_is_used_only_on_an_exact_lane_match(self):
        # `shipyard runner tag` answers `studio` on the Mac Studio while the
        # routing label is `pulp-host-macstudio`. Two vocabularies that agree on
        # m1/m5 and disagree here, so an exact match is the only safe rule: a
        # studio -> macstudio mapping is nowhere stated in this repo.
        defaults = _supervisor_default_labels(SUPERVISORS["linux"][0])
        sel, _, note = self._resolve("linux", defaults, None, shipyard="studio")
        self.assertFalse(sel)
        self.assertIn("pulp-host-studio", note)

        sel, resolved, _ = self._resolve("linux", defaults, None, shipyard="m5")
        self.assertTrue(sel)
        self.assertIn("pulp-host-m5", resolved)

    def test_an_undeclared_host_tag_is_rejected(self):
        defaults = _supervisor_default_labels(SUPERVISORS["linux"][0])
        sel, resolved, note = self._resolve("linux", defaults, "nosuchbox")
        self.assertFalse(sel)
        self.assertNotIn("pulp-host-nosuchbox", resolved)
        self.assertIn("no lane", note)

    def test_an_explicit_complete_label_set_needs_no_tag(self):
        # The escape hatch: --labels carrying its own host label is selectable
        # without any derivation, so ad-hoc routing still works.
        explicit = ["self-hosted", "Linux", "ARM64", "pulp-build-linux",
                    "pulp-host-m5"]
        sel, _, _ = self._resolve("linux", explicit, None)
        self.assertTrue(sel)


class TestSupervisorsRefuseToRegister(unittest.TestCase):
    """The scripts must ACT on an unresolvable label set, not just be able to
    compute one. Drives the real bash with stub `tart`/`gh`/`qemu` on PATH and
    asserts it dies before minting a JIT config — registration is the
    irreversible step, since a JIT runner appears in the fleet the moment it is
    minted and an operator then reads it as capacity."""

    @classmethod
    def setUpClass(cls):
        if os.name != "posix":
            raise unittest.SkipTest("supervisors are POSIX shell only")
        cls.tmp = tempfile.mkdtemp(prefix="runner-labels-")
        cls.stub_dir = Path(cls.tmp) / "bin"
        cls.stub_dir.mkdir()
        cls.minted = Path(cls.tmp) / "minted"
        for tool in ("tart", "qemu-system-aarch64"):
            (cls.stub_dir / tool).write_text("#!/bin/sh\nexit 0\n")
            (cls.stub_dir / tool).chmod(0o755)
        # A `gh` that records being called: reaching it at all means the
        # supervisor got as far as minting, which is the failure this asserts.
        gh = cls.stub_dir / "gh"
        gh.write_text(f'#!/bin/sh\ntouch "{cls.minted}"\nexit 1\n')
        gh.chmod(0o755)

    def _run(self, script, *args):
        self.minted.unlink(missing_ok=True)
        env = {
            **os.environ,
            "PATH": f"{self.stub_dir}:/usr/bin:/bin",
            "TART_HOME": self.tmp,          # satisfy the store precondition
            "PULP_RUNNER_HOST_TAG": "",     # no ambient declaration
        }
        return subprocess.run(["bash", str(script), "--once", *args],
                              capture_output=True, text=True, env=env, timeout=120)

    def test_the_bare_default_stops_before_minting(self):
        # THE REGRESSION, end to end: launched with nothing but its own
        # defaults — no flag, no env, no Shipyard on PATH — the supervisor must
        # refuse rather than mint a runner every Linux/Windows lane will ignore.
        # This is exactly how the LaunchAgent ran while 3 idle Linux runners sat
        # unselectable and 8 jobs queued.
        for platform, (script, _) in SUPERVISORS.items():
            with self.subTest(platform=platform):
                r = self._run(script)
                self.assertNotEqual(r.returncode, 0)
                self.assertIn("refusing to register", r.stderr)
                self.assertFalse(self.minted.exists(),
                                 "minted a JIT config for a runner nothing can select")

    def test_an_undeclared_host_tag_stops_before_minting(self):
        for platform, (script, _) in SUPERVISORS.items():
            with self.subTest(platform=platform):
                r = self._run(script, "--host-tag", "nosuchbox")
                self.assertNotEqual(r.returncode, 0)
                self.assertIn("refusing to register", r.stderr)
                self.assertFalse(self.minted.exists(),
                                 "minted a JIT config for a runner nothing can select")

    def test_a_declared_host_tag_gets_past_label_resolution(self):
        # The other half of the control: same stubs, valid tag — the label step
        # must NOT be what stops it, or the refusal above would prove nothing.
        for platform, (script, _) in SUPERVISORS.items():
            with self.subTest(platform=platform):
                r = self._run(script, "--host-tag", "m5")
                self.assertNotIn("refusing to register", r.stderr)


class TestSelectionRule(unittest.TestCase):
    """Selection uses GitHub's rule, not a looser one."""

    def test_every_label_must_match_not_merely_some(self):
        lanes = [{"variable": "V", "expect": ["self-hosted", "Linux", "a", "b"]}]
        self.assertFalse(labels_mod.selecting_lanes(
            ["self-hosted", "Linux", "a"], lanes))
        self.assertTrue(labels_mod.selecting_lanes(
            ["self-hosted", "Linux", "a", "b"], lanes))

    def test_a_superset_still_selects(self):
        lanes = [{"variable": "V", "expect": ["self-hosted", "Linux", "a"]}]
        self.assertTrue(labels_mod.selecting_lanes(
            ["self-hosted", "Linux", "a", "extra"], lanes))

    def test_matching_is_case_insensitive_like_github(self):
        # The repo spells the OS label `macos` in a supervisor default and
        # `macOS` in a lane; GitHub does not care and neither may this.
        lanes = [{"variable": "V", "expect": ["self-hosted", "macOS", "ARM64"]}]
        self.assertTrue(labels_mod.selecting_lanes(
            ["self-hosted", "macos", "arm64"], lanes))


# ── CLI surface ─────────────────────────────────────────────────────────


class TestCli(unittest.TestCase):
    def _run(self, runners_spec, variables, jobs, mode):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            (td / "r.json").write_text(json.dumps(runners_spec))
            (td / "v.json").write_text(json.dumps(
                [{"name": k, "value": v} for k, v in variables.items()]))
            (td / "j.json").write_text(json.dumps(jobs))
            return gate.main([
                "--mode", mode,
                "--contract", str(HERE / "runner_topology.json"),
                "--runners-json", str(td / "r.json"),
                "--variables-json", str(td / "v.json"),
                "--jobs-json", str(td / "j.json"),
            ])

    def test_report_mode_fails_on_the_live_black_hole_state(self):
        # Exactly the state observed on the fleet: the overflow lane routed at
        # pulp-build-vm, which no runner carries and no job has been served on.
        variables = {
            "PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON": json.dumps(VM_LANE),
        }
        rc = self._run(LIVE_RUNNERS, variables, [], "report")
        self.assertEqual(rc, 1)

    def test_hint_mode_never_fails(self):
        variables = {
            "PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON": json.dumps(VM_LANE),
        }
        rc = self._run(LIVE_RUNNERS, variables, [], "hint")
        self.assertEqual(rc, 0)

    def test_malformed_profile_fixture_is_an_input_error(self):
        with tempfile.TemporaryDirectory() as td:
            profile = Path(td) / "broken.toml"
            profile.write_text("not valid = [")
            rc = gate.main(["--mode", "report", "--fleet-profile", str(profile)])
        self.assertEqual(rc, 2)

    def test_toml_parser_is_lazy_for_existing_cli_modes(self):
        source = (HERE / "runner_topology_check.py").read_text()
        self.assertNotRegex(source, r"(?m)^import tomli(?:b)?$")


class TestSelectorParsing(unittest.TestCase):
    """Capacity is not the only way a lane fails to route.

    On 2026-08-16 a required check hung repo-wide because a `runs-on`
    interpolated a lane variable without `fromJSON`, collapsing the JSON array
    into one literal label. The value was HOSTED, so no amount of self-hosted
    capacity was relevant — and this tool reported green throughout, because
    its workflow attribution is a substring search that cannot tell a parsed
    reference from an interpolated one.
    """

    def _workflows(self, body: str) -> Path:
        directory = Path(tempfile.mkdtemp(prefix="pulp-topology-selectors-"))
        self.addCleanup(shutil.rmtree, directory, True)
        (directory / "gate.yml").write_text(body)
        return directory

    def test_unwrapped_second_variable_is_an_error(self):
        # The shape the required workflows actually use: two variables in one
        # selector. Wrapping only the first is what made the previous guard
        # skip the block entirely.
        directory = self._workflows(
            "jobs:\n"
            "  gate:\n"
            "    runs-on: >-\n"
            "      ${{ fromJSON(vars.PULP_LOCAL_LINUX_RUNS_ON_JSON || '\"ubuntu-latest\"') ||\n"
            "          (vars.PULP_AUTO_LINUX_RUNS_ON_JSON || 'ubuntu-latest') }}\n"
            "    steps:\n"
            "      - run: true\n"
        )
        findings = gate.check(contract([]), runners(), {}, [], directory)
        selectors = [f for f in findings if f.kind == "unparsed-selector"]
        self.assertEqual(len(selectors), 1, findings)
        self.assertEqual(selectors[0].variable, "PULP_AUTO_LINUX_RUNS_ON_JSON")
        self.assertEqual(selectors[0].level, gate.ERROR)

    def test_wrapped_selector_is_clean(self):
        # The control. Without it, a check that flagged everything would look
        # identical to a check that works.
        directory = self._workflows(
            "jobs:\n"
            "  gate:\n"
            "    runs-on: >-\n"
            "      ${{ fromJSON(vars.PULP_LOCAL_LINUX_RUNS_ON_JSON || '\"ubuntu-latest\"') }}\n"
            "    steps:\n"
            "      - run: true\n"
        )
        findings = gate.check(contract([]), runners(), {}, [], directory)
        self.assertEqual([f for f in findings if f.kind == "unparsed-selector"], [])

    def test_live_workflow_tree_is_clean(self):
        findings = gate.check(
            gate.load_contract(gate.DEFAULT_CONTRACT), runners(), {}, [],
            Path(__file__).resolve().parents[2] / ".github" / "workflows",
        )
        self.assertEqual(
            [f.detail for f in findings if f.kind == "unparsed-selector"], [])

    def test_offline_fixture_runs_without_a_workflow_tree(self):
        # workflows_dir is optional so fixture-driven runs keep working; a
        # missing tree must be silent rather than a fabricated finding.
        findings = gate.check(contract([]), runners(), {}, [], None)
        self.assertEqual([f for f in findings if f.kind == "unparsed-selector"], [])
        findings = gate.check(contract([]), runners(), {}, [], Path("/nonexistent"))
        self.assertEqual([f for f in findings if f.kind == "unparsed-selector"], [])


class TestRunnerInventoryScope(unittest.TestCase):
    """A repo-scoped query cannot see org runner groups.

    Pulp's Linux capacity lives in an org group, so a repo-only inventory
    reports zero Linux runners on a healthy fleet — and this inventory feeds
    black-hole adjudication, which would then condemn a lane that is being
    served perfectly well.
    """

    ORG_RUNNER = {
        "name": "pulp-auto-ephemeral-200", "status": "online",
        "labels": ["self-hosted", "Linux", "X64", "pulp-auto-linux-x64"],
    }

    def test_paginated_api_is_slurped_and_page_rows_are_flattened(self):
        pages = [
            {"total_count": 2, "runners": [self.ORG_RUNNER]},
            {"total_count": 2, "runners": [{
                "name": "pulp-auto-ephemeral-201", "status": "offline",
                "labels": ["self-hosted", "Linux"],
            }]},
        ]
        completed = subprocess.CompletedProcess(
            ["gh", "api"], 0, json.dumps(pages), "")
        with mock.patch.object(gate, "resolve_cli", return_value="gh"), \
                mock.patch.object(gate.subprocess, "run", return_value=completed) as run:
            payload = gate._api(["repos/Generous-Corp/pulp/actions/runners", "--paginate"])
        self.assertEqual(gate.parse_runners(payload)[0].name,
                         "pulp-auto-ephemeral-200")
        self.assertIn("--slurp", run.call_args.args[0])

    def test_slurped_variables_are_flattened(self):
        payload = [
            {"variables": [{"name": "PULP_A", "value": "a"}]},
            {"variables": [{"name": "PULP_B", "value": "b"}]},
        ]
        self.assertEqual(gate.parse_variables(payload),
                         {"PULP_A": "a", "PULP_B": "b"})

    def _api_returning(self, repo_payload, org_payload):
        def fake(args):
            payload = repo_payload if args[0].startswith("repos/") else org_payload
            if isinstance(payload, Exception):
                raise payload
            return payload
        return fake

    def test_org_runners_are_included(self):
        with mock.patch.object(gate, "_api", side_effect=self._api_returning(
            {"total_count": 0, "runners": []},
            {"total_count": 1, "runners": [self.ORG_RUNNER]},
        )):
            inventory = gate.fetch_runner_inventory("Generous-Corp/pulp")
        self.assertEqual([r.name for r in inventory.runners],
                         ["pulp-auto-ephemeral-200"])
        self.assertEqual(inventory.warnings, [])
        self.assertEqual(inventory.unread_scopes, [])

    def test_a_repo_runner_is_not_duplicated_by_the_org_scope(self):
        with mock.patch.object(gate, "_api", side_effect=self._api_returning(
            {"total_count": 1, "runners": [self.ORG_RUNNER]},
            {"total_count": 1, "runners": [self.ORG_RUNNER]},
        )):
            inventory = gate.fetch_runner_inventory("Generous-Corp/pulp")
        self.assertEqual(len(inventory.runners), 1)

    def test_org_permission_failure_warns_instead_of_silently_degrading(self):
        # Falling back to repo-only WITHOUT saying so would reproduce exactly
        # the misreading this scope-union exists to prevent.
        with mock.patch.object(gate, "_api", side_effect=self._api_returning(
            {"total_count": 0, "runners": []},
            subprocess.CalledProcessError(1, "ghapp", stderr="HTTP 403"),
        )):
            inventory = gate.fetch_runner_inventory("Generous-Corp/pulp")
        self.assertEqual(inventory.runners, [])
        self.assertEqual(len(inventory.warnings), 1)
        self.assertIn("orgs/Generous-Corp", inventory.warnings[0])
        self.assertIn("403", inventory.warnings[0])
        # The refusal must also travel as DATA, not only as prose: adjudication
        # downstream has to distinguish "answered none" from "would not answer".
        self.assertEqual(inventory.unread_scopes, ["orgs/Generous-Corp"])

    def test_row_count_disagreeing_with_total_count_is_flagged(self):
        # An empty rendered list next to total_count=3 reads as "no runners"
        # but means "you did not receive them".
        with mock.patch.object(gate, "_api", side_effect=self._api_returning(
            {"total_count": 3, "runners": []},
            {"total_count": 0, "runners": []},
        )):
            inventory = gate.fetch_runner_inventory("Generous-Corp/pulp")
        self.assertEqual(len(inventory.warnings), 1)
        self.assertIn("total_count=3", inventory.warnings[0])
        # A truncated answer is still an answer; only a refusal is unread.
        self.assertEqual(inventory.unread_scopes, [])

    def test_repo_endpoint_failure_still_propagates(self):
        # Only the ORG scope degrades gracefully. Losing the repo scope means
        # the inventory is unknown, which must reach main()'s exit-2 path.
        with mock.patch.object(gate, "_api", side_effect=self._api_returning(
            subprocess.CalledProcessError(1, "ghapp", stderr="boom"), None,
        )):
            with self.assertRaises(subprocess.CalledProcessError):
                gate.fetch_runner_inventory("Generous-Corp/pulp")


class TestRefusedCensusIsNotADeadLane(unittest.TestCase):
    """A refused scope is not evidence of an empty one.

    When the org runner scope refuses the query, every org-registered runner is
    invisible, so "no runner carries these labels" is a claim the check never
    established. It reports `visibility-incomplete` instead — at the SAME level,
    because a genuinely dead org-scoped lane is indistinguishable from an
    unreadable one, and a verdict demoted below ERROR would let a persistent
    token-scope regression report green hourly and auto-close its own tracker.
    """

    UNREAD = ["orgs/Generous-Corp"]

    def _unmatched_lane(self):
        # Labels no fixture runner carries: the census as read matches nothing.
        return lane(variable="PULP_LINUX_RUNS_ON_JSON", severity="required",
                    expect=["self-hosted", "Linux", "X64", "pulp-auto-linux-x64"])

    def _findings(self, unread):
        target = self._unmatched_lane()
        return gate.check(
            contract([target]), runners(),
            {target.variable: json.dumps(target.expect)}, [], None, unread)

    def test_refused_scope_reports_visibility_incomplete_at_error(self):
        findings = self._findings(self.UNREAD)
        self.assertEqual(kinds(findings), ["visibility-incomplete"])
        finding = findings[0]
        self.assertEqual(finding.level, gate.ERROR)
        self.assertIn("orgs/Generous-Corp", finding.detail)
        # The inverse risk must be stated, not implied: this verdict is loud
        # precisely because it cannot be told apart from a real black hole.
        self.assertIn(
            "a genuine black hole on an org-scoped lane looks exactly like this",
            finding.detail)
        self.assertIn("Administration: Read", finding.detail)
        self.assertIn("verify this lane's", finding.detail)

    def test_complete_census_still_reports_black_hole(self):
        # The control. Without it, a checker that simply stopped adjudicating
        # black holes at all would satisfy the test above.
        findings = self._findings([])
        self.assertEqual(kinds(findings), ["black-hole"])
        self.assertEqual(findings[0].level, gate.ERROR)

    def test_ephemeral_lane_without_evidence_also_defers_to_visibility(self):
        target = lane(variable="PULP_LINUX_RUNS_ON_JSON", severity="required",
                      provisioning="ephemeral",
                      expect=["self-hosted", "Linux", "X64", "pulp-auto-linux-x64"])
        variables = {target.variable: json.dumps(target.expect)}
        self.assertEqual(
            kinds(gate.check(contract([target]), runners(), variables, [],
                             None, self.UNREAD)),
            ["visibility-incomplete"])
        self.assertEqual(
            kinds(gate.check(contract([target]), runners(), variables, [],
                             None, [])),
            ["black-hole"])

    # Wording unique to the report FOOTER. Asserting on a phrase the finding
    # detail also carries would pass with the footer deleted — the assertion
    # would be about the finding, not about the summary it is meant to cover.
    FOOTER_MARKER = "WERE NOT FULLY OBSERVED"

    def test_report_summary_sends_the_operator_at_the_token_scope(self):
        # The rendered report is what the tracking issue shows first, and its
        # standing footer prescribes rerouting a lane — the wrong repair when
        # the real defect is a census that could not read a scope.
        report = gate.render(self._findings(self.UNREAD))
        self.assertIn(self.FOOTER_MARKER, report)
        self.assertIn("Repair the token scope", report)
        # ...and it stays out of the way when every verdict is a real one.
        self.assertNotIn(self.FOOTER_MARKER, gate.render(self._findings([])))

    def test_report_mode_still_exits_1_when_the_census_was_refused(self):
        # Exit code is the whole signal the workflow branches on, and its
        # tracking issue auto-closes on rc=0. Renaming the verdict must not
        # quiet the gate.
        target = self._unmatched_lane()
        with tempfile.TemporaryDirectory() as tmp:
            contract_path = Path(tmp) / "contract.json"
            contract_path.write_text(json.dumps({
                "lanes": [{
                    "variable": target.variable,
                    "purpose": "linux capacity served from an org runner group",
                    "expect": target.expect,
                    "provisioning": "persistent",
                    "severity": "required",
                }],
                "github_hosted_labels": ["macos-15"],
                "sentinels": ["local-only"],
            }))
            inventory = gate.RunnerInventory(runners=[], warnings=["refused"],
                                             unread_scopes=self.UNREAD)
            with mock.patch.object(gate, "fetch_runner_inventory",
                                   return_value=inventory), \
                 mock.patch.object(gate, "fetch_variables", return_value={
                     target.variable: json.dumps(target.expect)}):
                rc = gate.main([
                    "--mode", "report",
                    "--contract", str(contract_path),
                    "--workflows-dir", str(Path(tmp) / "no-workflows"),
                ])
        self.assertEqual(rc, 1)


class TestApiFailureHandling(unittest.TestCase):
    def test_api_failure_does_not_report_a_false_green(self):
        # A check that says OK because the API was unreachable is worse than
        # no check: exit 2 is distinct from both pass (0) and violation (1).
        with mock.patch.object(gate, "fetch_runner_inventory",
                               side_effect=subprocess.CalledProcessError(
                                   1, "ghapp", stderr="boom")):
            self.assertEqual(gate.main(["--mode", "report"]), 2)

    def test_missing_ghapp_is_advisory_in_hint_mode(self):
        with mock.patch.object(gate, "fetch_runner_inventory",
                               side_effect=FileNotFoundError):
            self.assertEqual(gate.main(["--mode", "hint"]), 0)



# ── Queue age: a dead provisioner behind healthy service history ────────

class TestStalledQueue(unittest.TestCase):
    """The release lane reported OK / "the provisioner is alive and idle" while
    two releases sat queued behind it for hours.

    Service history cannot expire, so a lane served for weeks and dead for
    hours satisfies it. These pin the distinguishing signal: queue AGE.
    """

    def _lane(self, **kw):
        return contract([lane(variable="PULP_X_RUNS_ON_JSON", expect=VM_LANE,
                              provisioning="ephemeral", **kw)])

    def _check(self, c, ages, served=None):
        return gate.check(
            c, runners(), {"PULP_X_RUNS_ON_JSON": json.dumps(VM_LANE)},
            [set(VM_LANE)] if served is None else served,
            queued_ages=gate.static_queued_ages(ages))

    def test_a_stalled_queue_overrides_healthy_service_history(self):
        # The exact regression. Service evidence is PRESENT — the pre-fix
        # check short-circuits to OK on it — but work has waited 9h36m.
        c = self._lane()
        f = self._check(c, [9 * 3600 + 36 * 60])
        self.assertEqual(kinds(f, gate.ERROR), ["queue-stalled"])
        self.assertEqual(kinds(f, gate.OK), [])

    def test_the_pre_fix_verdict_is_reproduced_without_the_provider(self):
        # Safety property: every caller that omits the provider keeps its
        # current verdict, so no existing fixture or lane changes meaning.
        c = self._lane()
        f = gate.check(c, runners(),
                       {"PULP_X_RUNS_ON_JSON": json.dumps(VM_LANE)},
                       [set(VM_LANE)])
        self.assertEqual(kinds(f, gate.OK), ["ephemeral-idle"])
        self.assertEqual(kinds(f, gate.ERROR), [])

    def test_a_young_queued_job_is_the_normal_jit_transient(self):
        # THE reason this check is queue-age and not queue-presence. On a JIT
        # lane the job queues first and the provisioner then boots, so a fresh
        # queued job is health, not failure. A presence-based check would fire
        # on every burst and be disabled within a week.
        c = self._lane()
        f = self._check(c, [30])
        self.assertEqual(kinds(f, gate.OK), ["ephemeral-idle"])
        self.assertEqual(kinds(f, gate.ERROR), [])

    def test_the_threshold_is_the_contract_value_not_a_constant(self):
        # Sweeps the boundary, which also proves the provider is CONSULTED:
        # an ignored provider would give the same verdict at every age.
        c = self._lane()
        c.queued_stall_seconds = 600
        verdicts = [bool(kinds(self._check(c, [age]), gate.ERROR))
                    for age in (0, 599, 600, 601)]
        self.assertEqual(verdicts, [False, False, True, True])

    def test_an_empty_queue_is_not_a_stall(self):
        c = self._lane()
        self.assertEqual(kinds(self._check(c, []), gate.OK), ["ephemeral-idle"])

    def test_the_oldest_queued_job_sets_the_verdict(self):
        # Two releases were queued; the check must speak for the older one.
        c = self._lane()
        f = self._check(c, [60, 9 * 3600, 120])
        self.assertEqual(kinds(f, gate.ERROR), ["queue-stalled"])
        self.assertIn("540m", f[0].detail)

    def test_a_stalled_dispatch_only_lane_is_also_caught(self):
        # dispatch-only lanes have the identical blindness: a manual job served
        # last month satisfies their history check too.
        c = self._lane(dispatch_only=True)
        f = self._check(c, [4 * 3600])
        self.assertEqual(kinds(f, gate.ERROR), ["queue-stalled"])

    def test_an_advisory_lane_stalls_at_warn_not_error(self):
        c = self._lane(severity="advisory")
        f = self._check(c, [9 * 3600])
        self.assertEqual(kinds(f, gate.WARN), ["queue-stalled"])
        self.assertEqual(kinds(f, gate.ERROR), [])

    def test_a_stall_outranks_a_black_hole_diagnosis(self):
        # No service history AND a stalled queue: report the live symptom,
        # which names work that is waiting right now.
        c = self._lane()
        f = self._check(c, [9 * 3600], served=[set(STUDIO_LANE)])
        self.assertEqual(kinds(f, gate.ERROR), ["queue-stalled"])


class TestQueuedJobAgeFetch(unittest.TestCase):
    """The live provider. Filtering is the whole instrument: a queued job on a
    different lane must not incriminate this one."""

    def _api(self, jobs):
        def fake(args):
            if "status=queued" in args[0]:
                return {"workflow_runs": [{"id": 1, "created_at": None}]}
            return {"jobs": jobs}
        return fake

    def test_only_jobs_with_the_exact_label_set_count(self):
        from datetime import datetime, timedelta, timezone
        old = (datetime.now(timezone.utc) - timedelta(hours=9)).isoformat()
        jobs = [
            {"status": "queued", "labels": VM_LANE, "created_at": old},
            {"status": "queued", "labels": STUDIO_LANE, "created_at": old},
            {"status": "queued", "labels": VM_LANE + ["extra"], "created_at": old},
            {"status": "completed", "labels": VM_LANE, "created_at": old},
        ]
        with mock.patch.object(gate, "_api", self._api(jobs)):
            ages = gate.fetch_queued_job_ages("o/r", VM_LANE)
        # CONTROL: exactly one of the four qualifies, and it reads ~9h.
        self.assertEqual(len(ages), 1)
        self.assertGreater(ages[0], 8 * 3600)

    def test_no_queued_jobs_reads_empty_not_stalled(self):
        with mock.patch.object(gate, "_api", self._api([])):
            self.assertEqual(gate.fetch_queued_job_ages("o/r", VM_LANE), [])


# ── Per-host service silence ────────────────────────────────────────────
#
# The census reads the same jobs API the lane checks already read, and keeps
# the two fields those throw away: runner_name and completed_at. Fixtures are
# jobs-API-shaped so a shape change in the real payload breaks them here.

NOW = datetime(2026, 9, 11, 12, 0, 0, tzinfo=timezone.utc)

HOST_MAP = {
    "m3": ["studio-"],
    "m5": ["m5-", "pulp-preamble-m5"],
    "m1": ["m1-"],
}

# Every host is observed serving this set on the live fleet, so it is the set
# sibling demand is measured over.
GATE_LABELS = ["self-hosted", "macOS", "ARM64",
               "pulp-build", "pulp-build-pr-head", "pulp-build-vm"]
# Only m5 serves preamble, so a preamble job is demand against nobody else.
PREAMBLE_LABELS = ["self-hosted", "macOS", "ARM64", "pulp-preamble"]

HOST_RUNNERS = [
    {"name": "pulp-preamble-m5", "status": "online",
     "labels": ["self-hosted", "macOS", "ARM64", "pulp-preamble"]},
]


def ago(hours, base=NOW):
    return (base - timedelta(hours=hours)).strftime("%Y-%m-%dT%H:%M:%SZ")


def job(runner_name, hours_ago, labels=None, status="completed",
        conclusion="success", name="build", base=NOW, run_id=None):
    """One jobs-API job object, shaped exactly as the live endpoint returns."""
    payload = {
        "name": name,
        "status": status,
        "conclusion": conclusion,
        "runner_name": runner_name,
        "completed_at": None if status != "completed" else ago(hours_ago, base),
        "labels": list(GATE_LABELS if labels is None else labels),
    }
    if run_id is not None:
        payload["run_id"] = run_id
    return payload


def host_contract(**kw):
    c = contract([])
    c.hosts = {host: list(prefixes) for host, prefixes in HOST_MAP.items()}
    c.host_silence_hours = 6
    c.host_demand_min_jobs = 5
    c.host_observation_hours = 72
    c.host_max_runs = 400
    c.host_severity = gate.INFO
    for key, value in kw.items():
        setattr(c, key, value)
    return c


def census(records_json, *, runner_specs=HOST_RUNNERS, degraded=None, **kw):
    return gate.classify_host_silence(
        host_contract(**kw),
        gate.parse_service_records(records_json),
        gate.parse_runners(list(runner_specs)),
        now=NOW,
        degraded=degraded,
    )


def busy_siblings(host_prefix, count, hours_ago=1.0, labels=None):
    """`count` completed sibling jobs inside the silence window."""
    return [job(f"{host_prefix}{i}", hours_ago, labels=labels)
            for i in range(count)]


class TestHostSilenceHealthyFleet(unittest.TestCase):
    def test_all_three_hosts_serving_fires_nothing(self):
        records = (busy_siblings("studio-11-", 4)
                   + busy_siblings("m5-pulp-gate-01-", 4)
                   + busy_siblings("m1-pulp-gate-01-", 4))
        findings = census(records)
        # m5 declares two prefixes, so it carries the per-lane census line AND
        # two lane verdicts: its gate lane served, its preamble lane has no job
        # in the window at all. The declared-but-idle lane is reported as
        # unobserved rather than folded into its sibling's health, which is the
        # whole point of the lane being the unit. Nothing is silent here.
        self.assertEqual(kinds(findings),
                         ["host-lane-census"] + ["host-last-served"] * 3
                         + ["host-unobserved"])
        # CONTROL: the instrument can fire on this same fixture shape: drop
        # m1's jobs back past the window and it does.
        quiet = (busy_siblings("studio-11-", 6)
                 + busy_siblings("m5-pulp-gate-01-", 6)
                 + busy_siblings("m1-pulp-gate-01-", 1, hours_ago=30))
        self.assertIn("host-silent", kinds(census(quiet)))

    def test_last_served_line_names_the_timestamp(self):
        records = busy_siblings("studio-11-", 1, hours_ago=2)
        served = [f for f in census(records) if f.variable == "m3"]
        self.assertEqual([f.kind for f in served], ["host-last-served"])
        self.assertIn(ago(2), served[0].detail)


class TestHostSilenceIdleNight(unittest.TestCase):
    def test_silence_without_sibling_demand_is_not_a_verdict(self):
        # The whole fleet went quiet: m5 is silent, but so is everything it
        # could have taken work from. Four sibling jobs is below the gate.
        records = ([job("m5-pulp-gate-01-1", 11)]
                   + busy_siblings("studio-11-", 2)
                   + busy_siblings("m1-pulp-gate-01-", 2))
        findings = census(records)
        # The census line is keyed to the host; the verdict is keyed to the
        # lane that earned it.
        self.assertEqual([f.kind for f in findings if f.variable == "m5"],
                         ["host-lane-census"])
        self.assertEqual([f.kind for f in findings if f.variable == "m5/m5-"],
                         ["host-idle"])
        self.assertEqual(kinds(findings, gate.INFO).count("host-silent"), 0)

    def test_one_more_sibling_job_crosses_the_demand_gate(self):
        # CONTROL for the test above, on the same instrument and target: the
        # ONLY change is a fifth sibling job.
        records = ([job("m5-pulp-gate-01-1", 11)]
                   + busy_siblings("studio-11-", 3)
                   + busy_siblings("m1-pulp-gate-01-", 2))
        silent = [f for f in census(records) if f.kind == "host-silent"]
        self.assertEqual([f.variable for f in silent], ["m5/m5-"])


class TestHostSilenceM5Shape(unittest.TestCase):
    """The incident this rule exists for: up, registered, serving nothing."""

    def records(self):
        return ([job("m5-pulp-gate-01-1", 11, name="build-macos")]
                + busy_siblings("studio-11-", 6)
                + busy_siblings("m1-pulp-gate-01-", 3))

    def test_silent_lane_is_reported_once(self):
        # A fused host must not produce one verdict per prefix when only one
        # of its lanes stopped. The qualifier names which lane it was.
        silent = [f for f in census(self.records()) if f.kind == "host-silent"]
        self.assertEqual([f.variable for f in silent], ["m5/m5-"])

    def test_detail_carries_the_hours_and_the_sibling_count(self):
        silent = [f for f in census(self.records()) if f.kind == "host-silent"][0]
        self.assertIn("served no jobs for 11.0h", silent.detail)
        # One count, then the split that says which witness carried it: nine
        # jobs this lane serves completed elsewhere, all nine of them on a
        # sibling lane carrying a label set it serves.
        self.assertIn("while 9 job(s) it serves completed elsewhere", silent.detail)
        self.assertIn("(9 carrying a label set it serves, 0 a job only it is "
                      "observed to run)", silent.detail)

    def test_detail_carries_the_episode_key(self):
        silent = [f for f in census(self.records()) if f.kind == "host-silent"][0]
        self.assertIn(f"Last served {ago(11)} (episode key)", silent.detail)

    def test_the_registration_discriminator_stays_with_its_own_lane(self):
        # Up but not serving vs powered off: the persistent registration is
        # what separates them, and it is read from the runners API the checker
        # already queries. It is scoped to the lane that owns the runner --
        # m5's online preamble registration is NOT evidence about the ephemeral
        # gate lane beside it, and reporting it there would restate the
        # substitution the per-host verdict used to make.
        findings = census(self.records())
        silent = [f for f in findings if f.kind == "host-silent"][0]
        self.assertEqual(silent.variable, "m5/m5-")
        self.assertIn("no runner registered under the prefix 'm5-'",
                      silent.detail)
        self.assertNotIn("pulp-preamble-m5=online", silent.detail)
        # CONTROL: the discriminator IS reported, on the lane it describes.
        preamble = [f for f in findings
                    if f.variable == "m5/pulp-preamble-m5"][0]
        self.assertIn("pulp-preamble-m5=online", preamble.detail)

    def test_detail_carries_the_jobs_that_prove_demand(self):
        silent = [f for f in census(self.records()) if f.kind == "host-silent"][0]
        self.assertIn("studio-11-0", silent.detail)
        self.assertIn(ago(1), silent.detail)

    def test_a_powered_off_host_is_reported_as_unregistered(self):
        silent = [f for f in census(self.records(), runner_specs=[])
                  if f.kind == "host-silent"][0]
        self.assertIn("no runner registered under the prefix 'm5-'",
                      silent.detail)


class TestHostLaneCensus(unittest.TestCase):
    """A fused host's lanes are judged apart, not as one host.

    m5 declares two prefixes: the ephemeral gate lane `m5-` and the persistent
    `pulp-preamble-m5` runner. Under a host-scoped predicate a completion on
    either read as the host serving, so the cheap always-up lane vouched for
    the expensive gate lane that had stopped -- the shape of the incident the
    rule exists for, and the one thing a host verdict cannot show. The lane is
    therefore the unit of judgment, and the host line is inventory only.
    """

    def records(self):
        # The gate lane stopped 11h ago; the preamble runner served 1h ago.
        return ([job("m5-pulp-gate-01-1", 11, name="build-macos"),
                 job("pulp-preamble-m5", 1)]
                + busy_siblings("studio-11-", 6)
                + busy_siblings("m1-pulp-gate-01-", 3))

    def test_a_healthy_lane_cannot_vouch_for_the_one_beside_it(self):
        # The alibi, removed. The preamble runner served an hour ago and the
        # gate lane beside it has served nothing for 11h; the host is reported
        # silent on the lane that stopped, not excused by the lane that did not.
        findings = census(self.records())
        self.assertEqual([f.kind for f in findings if f.variable == "m5/m5-"],
                         ["host-silent"])
        # CONTROL: the sibling lane is separately, honestly reported healthy --
        # so the verdict above is lane separation, not a blanket pessimism that
        # would report any fused host silent.
        self.assertEqual(
            [f.kind for f in findings if f.variable == "m5/pulp-preamble-m5"],
            ["host-last-served"])
        # The host line carries no verdict of its own any more.
        self.assertEqual([f.kind for f in findings if f.variable == "m5"],
                         ["host-lane-census"])

    def test_the_census_reports_the_lanes_apart(self):
        lane = [f for f in census(self.records())
                if f.kind == "host-lane-census" and f.variable == "m5"][0]
        self.assertIn("m5-: 1 job(s), last 660m ago", lane.detail)
        self.assertIn("pulp-preamble-m5: 1 job(s), last 60m ago", lane.detail)

    def test_a_lane_with_no_completion_says_so(self):
        records = ([job("pulp-preamble-m5", 1)]
                   + busy_siblings("studio-11-", 6))
        lane = [f for f in census(records)
                if f.kind == "host-lane-census" and f.variable == "m5"][0]
        self.assertIn("m5-: no completion in window", lane.detail)

    def test_a_single_prefix_host_emits_no_lane_census(self):
        # The control. m1 and m3 declare one prefix each, so a per-prefix line
        # would restate the host line; if this ever returns a finding the
        # emission is firing on something other than prefix fusion.
        lanes = [f.variable for f in census(self.records())
                 if f.kind == "host-lane-census"]
        self.assertEqual(lanes, ["m5"])


class TestHostSilenceDemandWitnesses(unittest.TestCase):
    """One question, two independent witnesses, counted as one total.

    The question is always the same: did the work this lane serves keep
    flowing while the lane served nothing? "Flowing elsewhere" has two
    readings, and neither subsumes the other.

    By LABEL SET -- another declared lane completed jobs carrying a label set
    this lane is observed to serve. It proves the work stayed inside the
    self-hosted fleet, and it is the only witness available for a lane whose
    job names its siblings also run.

    By JOB NAME -- a job definition only this lane is observed to run
    completed off the lane, hosted runners included. It is the only witness
    that survives a reroute, because a reroute changes the label set by
    definition; and it is the only witness a singleton lane has at all,
    because a singleton has no sibling to carry its labels.

    m5's preamble lane is the live singleton: it serves ["self-hosted"
    "macOS" "ARM64" "pulp-preamble"] and no other declared lane has ever
    served that set, so the label-set witness scores zero against it however
    hard the rest of the fleet is working.
    """

    def preamble(self, hours_ago, name):
        return job("pulp-preamble-m5", hours_ago,
                   labels=PREAMBLE_LABELS, name=name)

    def elsewhere(self, count, name="resolve-provider", hours_ago=2.0,
                  runner="hosted-runner-{i}", run_id=None):
        """`count` of this lane's jobs, completing on a hosted runner."""
        return [job(runner.format(i=i), hours_ago, name=name,
                    labels=["macos-15"],
                    run_id=None if run_id is None else run_id.format(i=i))
                for i in range(count)]

    def records(self, displaced=6, **kw):
        # The preamble lane last served 26h ago; every gate lane is busy.
        return ([self.preamble(26 + i, n) for i, n in
                 enumerate(("resolve-provider", "classify",
                            "protected-receipt-reuse"))]
                + busy_siblings("studio-11-", 6)
                + busy_siblings("m5-pulp-gate-01-", 6)
                + busy_siblings("m1-pulp-gate-01-", 3)
                + self.elsewhere(displaced, **kw))

    def lane(self, records):
        return [f for f in census(records)
                if f.variable == "m5/pulp-preamble-m5"]

    def test_work_that_kept_flowing_elsewhere_is_the_demand(self):
        found = self.lane(self.records(displaced=6))
        self.assertEqual([f.kind for f in found], ["host-silent"])
        # One total, then the split that says which witness carried it.
        self.assertIn("while 6 job(s) it serves completed elsewhere",
                      found[0].detail)
        self.assertIn("(0 carrying a label set it serves, 6 a job only it is "
                      "observed to run)", found[0].detail)
        # The proof names the runner that took the work, so the claim can be
        # checked without re-querying. That the thief is a HOSTED runner is
        # the normal case, not a disqualifier: rerouting a broken lane's jobs
        # to a hosted runner is the most common way its silence gets hidden.
        # It matches no declared prefix, so it is named off-fleet rather than
        # attributed to a host it does not belong to.
        self.assertIn("off-fleet hosted-runner-0 resolve-provider",
                      found[0].detail)

    def test_a_busy_fleet_is_not_demand_on_a_lane_nothing_can_substitute_for(self):
        # Fifteen gate jobs completed inside the silence window and NOT ONE is
        # demand on this lane, because no gate lane serves the label set it
        # serves. The label-set witness here is unmeasurable by construction,
        # not merely unmet, which is why it cannot be the only witness.
        found = self.lane(self.records(displaced=0))
        self.assertEqual([f.kind for f in found], ["host-idle"])
        self.assertIn("only 0 job(s) it serves completed elsewhere",
                      found[0].detail)
        # CONTROL: the same instrument, the same fixtures, a lane that DOES
        # have siblings carrying its label set -- and the verdict fires. The
        # zero above is the fleet's shape, not a broken measurement.
        control = ([job("studio-11-0", 11)]
                   + busy_siblings("m5-pulp-gate-01-", 6)
                   + busy_siblings("m1-pulp-gate-01-", 3))
        self.assertEqual(
            [f.kind for f in census(control) if f.variable == "m3"],
            ["host-silent"])

    def test_below_the_demand_gate_there_is_still_no_verdict(self):
        found = self.lane(self.records(displaced=4))
        self.assertEqual([f.kind for f in found], ["host-idle"])
        self.assertIn("only 4 job(s)", found[0].detail)
        self.assertIn("needs 5", found[0].detail)

    def test_a_name_a_sibling_also_runs_is_not_this_lane_s_signature(self):
        # The preamble lane did run a job named "build" -- but so does every
        # gate lane, so the name is not its signature and its appearance
        # elsewhere proves nothing. Without this guard a generic name is
        # exactly what manufactures displacement out of unrelated work.
        shared = (self.records(displaced=6, name="build")
                  + [self.preamble(26, "build")])
        self.assertEqual([f.kind for f in self.lane(shared)], ["host-idle"])
        # CONTROL: byte-identical records but for the displaced jobs' name,
        # same count, same window -- and the verdict fires. The guard
        # discriminates between names; it does not suppress the witness.
        owned = (self.records(displaced=6, name="protected-receipt-reuse")
                 + [self.preamble(26, "build")])
        self.assertEqual([f.kind for f in self.lane(owned)], ["host-silent"])

    def test_a_lane_with_a_real_sibling_takes_the_label_set_path(self):
        # Give a gate lane preamble-labelled work and the label sets are no
        # longer disjoint, so the label-set witness is measurable and carries
        # the finding on its own.
        records = (self.records(displaced=0)
                   + busy_siblings("studio-11-p", 6, labels=PREAMBLE_LABELS))
        found = self.lane(records)
        self.assertEqual([f.kind for f in found], ["host-silent"])
        self.assertIn("(6 carrying a label set it serves, 0 a job only it is "
                      "observed to run)", found[0].detail)

    def test_a_stale_sibling_completion_cannot_switch_the_name_witness_off(self):
        # A sibling that carried this lane's label set ONCE, 40h ago, and has
        # served nothing since. It is history, not demand: it says a sibling
        # once could have taken this work, and says nothing about the 6h the
        # lane has been silent. Reading it as a gate let 72h of history
        # disable a 6h measurement, and one stale row from a lane that had
        # itself since died was enough to do it.
        stale = self.records(displaced=6) + [
            job("m5-pulp-gate-01-stale", 40, labels=PREAMBLE_LABELS,
                name="macos")]
        found = self.lane(stale)
        self.assertEqual([f.kind for f in found], ["host-silent"])
        self.assertIn("(0 carrying a label set it serves, 6 a job only it is "
                      "observed to run)", found[0].detail)
        # CONTROL: the same stale sibling, the displaced work removed. The
        # finding tracks the evidence, not the code path it arrived by.
        quiet = self.records(displaced=0) + [
            job("m5-pulp-gate-01-stale", 40, labels=PREAMBLE_LABELS,
                name="macos")]
        self.assertEqual([f.kind for f in self.lane(quiet)], ["host-idle"])

    def test_only_a_completion_disowns_a_job_name(self):
        # A sibling lane is RUNNING a job named like one of this lane's. It
        # has not finished it, so it is not yet evidence that the name is
        # shared -- and treating it as evidence hands any concurrent job a
        # veto over the whole verdict.
        inflight = self.records(displaced=6) + [
            job("m5-pulp-gate-01-9", 0, status="in_progress", conclusion=None,
                name="resolve-provider")]
        self.assertEqual([f.kind for f in self.lane(inflight)],
                         ["host-silent"])
        # CONTROL: the same record, completed. Now the name genuinely is
        # shared, ownership is lost, and the name witness must go quiet.
        completed = self.records(displaced=6) + [
            job("m5-pulp-gate-01-9", 2, name="resolve-provider")]
        self.assertEqual([f.kind for f in self.lane(completed)],
                         ["host-idle"])

    def test_the_threshold_counts_distinct_work_not_rows(self):
        # Five rows, one job, one runner: a matrix leg re-fired, or somebody
        # hitting rerun four times. Five rows of the same work is one job's
        # worth of demand, not five.
        reruns = self.records(displaced=5, runner="hosted-runner-0")
        found = self.lane(reruns)
        self.assertEqual([f.kind for f in found], ["host-idle"])
        self.assertIn("only 1 job(s)", found[0].detail)
        # CONTROL: the same five rows spread over five runners is five
        # distinct pieces of work, and convicts.
        self.assertEqual([f.kind for f in self.lane(self.records(displaced=5))],
                         ["host-silent"])

    def test_distinct_work_is_a_run_not_a_runner_name(self):
        # A hosted runner is named "GitHub Actions <id>" with a fresh id per
        # job, so five reruns of one job report five different runner names
        # and a runner-name key collapses none of them -- on exactly the
        # runners displaced work lands on. The run is what identifies the
        # work, so five rows of one run count once and stay under the gate.
        one_run = self.records(displaced=5, runner="GitHub Actions 100007{i}",
                               run_id="34801701064")
        found = self.lane(one_run)
        self.assertEqual([f.kind for f in found], ["host-idle"])
        self.assertIn("only 1 job(s)", found[0].detail)
        # CONTROL: the same five distinctly-named runners in five distinct
        # runs are five pieces of work, and convict.
        five_runs = self.records(displaced=5,
                                 runner="GitHub Actions 100007{i}",
                                 run_id="3480170106{i}")
        self.assertEqual([f.kind for f in self.lane(five_runs)],
                         ["host-silent"])

    def test_one_run_of_distinct_jobs_is_distinct_work(self):
        # A run holds many job definitions, so collapsing by run alone would
        # read a whole rerouted workflow -- every job this lane owns, moved
        # off it at once -- as a single piece of demand. The name is the
        # other half of the key for exactly that case.
        names = ("resolve-provider", "classify", "protected-receipt-reuse",
                 "seed-cache", "emit-manifest")
        served = [self.preamble(26 + i, n) for i, n in enumerate(names)]
        one_run = (served
                   + busy_siblings("studio-11-", 6)
                   + busy_siblings("m5-pulp-gate-01-", 6)
                   + busy_siblings("m1-pulp-gate-01-", 3)
                   + [job("GitHub Actions 1000071044", 2.0, name=n,
                          labels=["macos-15"], run_id="34801701064")
                      for n in names])
        found = self.lane(one_run)
        self.assertEqual([f.kind for f in found], ["host-silent"])
        self.assertIn("5 a job only it is observed to run", found[0].detail)
        # CONTROL: the same five rows under one name, one run, is one piece
        # of work however many rows it takes, and stays under the gate.
        same_name = (served
                     + busy_siblings("studio-11-", 6)
                     + busy_siblings("m5-pulp-gate-01-", 6)
                     + busy_siblings("m1-pulp-gate-01-", 3)
                     + [job("GitHub Actions 100007104%d" % i, 2.0,
                            name="resolve-provider", labels=["macos-15"],
                            run_id="34801701064")
                        for i in range(5)])
        self.assertEqual([f.kind for f in self.lane(same_name)], ["host-idle"])

    def test_a_lane_no_witness_can_reach_is_unmeasurable_not_idle(self):
        # No sibling serves a label set it serves, and every job name it ran
        # was also run by a declared lane. Neither witness exists, so nothing
        # about this lane can be measured at all. Reporting that in the same
        # words as a quiet fleet is how a structural blind spot reads as a
        # clean bill of health.
        blind = ([self.preamble(26, "build")]
                 + busy_siblings("studio-11-", 6)
                 + busy_siblings("m1-pulp-gate-01-", 3))
        found = self.lane(blind)
        self.assertEqual([f.kind for f in found], ["host-unmeasurable"])
        self.assertIn("Not idle", found[0].detail)
        # CONTROL: give the lane one job name of its own and the work to go
        # with it, and the same fixture convicts. Unmeasurable is a property
        # of the evidence available, not a lane that can never be judged.
        seen = (blind + [self.preamble(26, "resolve-provider")]
                + self.elsewhere(6))
        self.assertEqual([f.kind for f in self.lane(seen)], ["host-silent"])


class TestHostSilenceEpisode(unittest.TestCase):
    def test_the_episode_key_is_stable_across_sweeps(self):
        # A deliberate power-off fires once per episode. The workflow closes on
        # a NEWER last_served, so two sweeps of an unchanged outage must carry
        # the same key or the tracker would churn hourly.
        records = ([job("m1-pulp-gate-01-1", 20)]
                   + busy_siblings("studio-11-", 6))
        first = [f for f in census(records) if f.kind == "host-silent"][0]
        second = [f for f in census(records) if f.kind == "host-silent"][0]
        self.assertEqual(first.detail, second.detail)
        self.assertIn(ago(20), first.detail)

    def test_serving_again_ends_the_episode(self):
        served_again = ([job("m1-pulp-gate-01-1", 20),
                         job("m1-pulp-gate-01-2", 1)]
                        + busy_siblings("studio-11-", 6))
        findings = census(served_again)
        self.assertEqual([f.kind for f in findings if f.variable == "m1"],
                         ["host-last-served"])


class TestHostSilenceBootstrap(unittest.TestCase):
    def test_a_host_with_no_mapped_job_is_unobserved_not_silent(self):
        # m1 has never reported. A host that has never served must not be able
        # to page, and a decommissioned host must fall out on its own.
        records = busy_siblings("studio-11-", 8) + busy_siblings("m5-gate-", 8)
        findings = census(records)
        self.assertEqual([f.kind for f in findings if f.variable == "m1"],
                         ["host-unobserved"])
        self.assertEqual([f.level for f in findings if f.variable == "m1"],
                         [gate.INFO])

    def test_unobserved_survives_heavy_sibling_demand(self):
        # CONTROL: demand is far past the gate, so only the bootstrap rule can
        # be what keeps m1 quiet.
        records = busy_siblings("studio-11-", 40)
        m1 = [f for f in census(records) if f.variable == "m1"]
        self.assertEqual([f.kind for f in m1], ["host-unobserved"])


class TestHostSilenceInFlight(unittest.TestCase):
    def test_a_host_mid_job_has_not_stopped_serving(self):
        # Measured live: m1 had zero COMPLETED build.yml jobs in 6h with two
        # runners online and busy. A host mid-job has not stopped serving, and
        # a wedged job is the stale-run reaper's failure, not this one's.
        records = ([job("m1-pulp-gate-01-1", 20),
                    job("m1-pulp-gate-slot2-02-9", 0, status="in_progress",
                        conclusion=None)]
                   + busy_siblings("studio-11-", 8))
        findings = census(records)
        self.assertEqual([f.kind for f in findings if f.variable == "m1"],
                         ["host-serving-inflight"])

    def test_without_the_in_flight_job_the_same_fixture_fires(self):
        # CONTROL on the same instrument and target: remove only the running
        # job and the verdict appears.
        records = ([job("m1-pulp-gate-01-1", 20)]
                   + busy_siblings("studio-11-", 8))
        self.assertEqual([f.kind for f in census(records) if f.variable == "m1"],
                         ["host-silent"])


class TestHostSilenceLabelScope(unittest.TestCase):
    def test_a_label_set_this_host_never_serves_is_not_demand(self):
        # m5 runs the preamble lane m1 and m3 do not serve. 30 preamble jobs
        # are not evidence that m1 was passed over. In this fixture m1 is the
        # only lane serving its own label set AND the only name it ran is a
        # name the preamble lane ran too, so neither witness exists for it --
        # which is host-unmeasurable, not host-silent. The claim under test is
        # the negative one, and it holds: 30 jobs of the wrong shape do not
        # convict.
        records = ([job("m1-pulp-gate-01-1", 20)]
                   + [job(f"pulp-preamble-m5", 1, labels=PREAMBLE_LABELS)] * 30)
        self.assertEqual([f.kind for f in census(records) if f.variable == "m1"],
                         ["host-unmeasurable"])

    def test_a_label_set_this_host_does_serve_is_demand(self):
        # CONTROL: same host, same silence, same count, and only the label set
        # changes, to one m1 is observed serving.
        records = ([job("m1-pulp-gate-01-1", 20)]
                   + busy_siblings("m5-pulp-gate-01-", 30))
        self.assertEqual([f.kind for f in census(records) if f.variable == "m1"],
                         ["host-silent"])


class TestHostPrefixMapDrift(unittest.TestCase):
    def test_a_full_lane_rename_reports_a_broken_map_not_silence(self):
        records = [job(f"renamed-gate-{i}", 1) for i in range(9)]
        findings = census(records)
        self.assertEqual(kinds(findings), ["host-map-broken"] * 3)
        self.assertEqual([f.kind for f in findings].count("host-silent"), 0)

    def test_the_same_names_under_a_matching_map_do_not_report_drift(self):
        # CONTROL: the identical record count with names the map covers.
        records = ([job(f"studio-11-{i}", 1) for i in range(3)]
                   + [job(f"m5-gate-{i}", 1) for i in range(3)]
                   + [job(f"m1-gate-{i}", 1) for i in range(3)])
        self.assertEqual(kinds(census(records)),
                         ["host-lane-census"] + ["host-last-served"] * 3
                         + ["host-unobserved"])

    def test_a_partial_rename_is_visible_every_sweep(self):
        records = (busy_siblings("studio-11-", 4)
                   + busy_siblings("m5-gate-", 4)
                   + busy_siblings("m1-gate-", 4)
                   + [job("renamed-gate-1", 1)])
        findings = census(records)
        unmapped = [f for f in findings if f.kind == "host-map-unmapped"]
        self.assertEqual(len(unmapped), 1)
        self.assertIn("renamed-gate-1", unmapped[0].detail)
        # Silence is still adjudicated: a partial rename is not a blackout.
        self.assertEqual(kinds(findings).count("host-last-served"), 3)

    def test_a_hosted_only_window_cannot_break_the_map(self):
        # GitHub-hosted runner names never match a fleet prefix, so counting
        # them would let a quiet weekend read as a lane rename.
        hosted = [{"name": "build", "status": "completed", "conclusion": "success",
                   "runner_name": f"GitHub Actions {i}", "completed_at": ago(1),
                   "labels": ["ubuntu-latest"]} for i in range(12)]
        findings = census(hosted)
        # Four declared lanes across three hosts, none of them observed.
        self.assertEqual(kinds(findings), ["host-unobserved"] * 4)


class TestHostSilenceDegradedGuard(unittest.TestCase):
    def test_an_unread_window_suppresses_every_silence_verdict(self):
        records = ([job("m5-pulp-gate-01-1", 11)]
                   + busy_siblings("studio-11-", 9))
        findings = census(records, degraded=["jobs for run 42 could not be read"])
        self.assertEqual(kinds(findings), ["host-silence-degraded"])
        self.assertIn("run 42", findings[0].detail)

    def test_the_same_records_without_the_degradation_do_fire(self):
        # CONTROL: the guard is what suppressed it, not the fixture.
        records = ([job("m5-pulp-gate-01-1", 11)]
                   + busy_siblings("studio-11-", 9))
        self.assertIn("host-silent", kinds(census(records)))


class TestServiceRecordParsing(unittest.TestCase):
    def test_a_skipped_job_is_not_service(self):
        # 369 of 654 jobs in a measured 12h window carried runner_name null.
        skipped = [{"name": "gate", "status": "completed", "conclusion": "skipped",
                    "runner_name": None, "completed_at": ago(1),
                    "labels": GATE_LABELS}]
        self.assertEqual(gate.parse_service_records(skipped), [])

    def test_a_real_job_survives_the_filter(self):
        # CONTROL: the filter is not rejecting everything.
        self.assertEqual(
            len(gate.parse_service_records([job("m5-gate-1", 1)])), 1)

    def test_host_last_served_takes_the_newest_completion(self):
        records = gate.parse_service_records([
            job("m5-gate-1", 9), job("m5-gate-2", 3), job("studio-1", 1)])
        self.assertEqual(gate.host_last_served(records, ["m5-"]),
                         gate._parse_ts(ago(3)))

    def test_host_last_served_ignores_a_running_job(self):
        records = gate.parse_service_records([
            job("m5-gate-1", 9),
            job("m5-gate-2", 0, status="in_progress", conclusion=None)])
        self.assertEqual(gate.host_last_served(records, ["m5-"]),
                         gate._parse_ts(ago(9)))

    def test_a_stamp_on_a_job_that_is_not_completed_does_not_count(self):
        # Defence in depth. The live API reports completed_at only on a
        # completed job, so a stamp on a running one is malformed input;
        # crediting it would let work that has not finished pass for service.
        malformed = [{"name": "build", "status": "in_progress",
                      "conclusion": None, "runner_name": "m5-gate-2",
                      "completed_at": ago(0), "labels": GATE_LABELS}]
        records = gate.parse_service_records(malformed + [job("m5-gate-1", 9)])
        self.assertEqual(gate.host_last_served(records, ["m5-"]),
                         gate._parse_ts(ago(9)))

    def test_the_same_stamp_on_a_completed_job_does_count(self):
        # CONTROL: only the status differs, and the newer stamp then wins.
        well_formed = [{"name": "build", "status": "completed",
                        "conclusion": "success", "runner_name": "m5-gate-2",
                        "completed_at": ago(0), "labels": GATE_LABELS}]
        records = gate.parse_service_records(well_formed + [job("m5-gate-1", 9)])
        self.assertEqual(gate.host_last_served(records, ["m5-"]),
                         gate._parse_ts(ago(0)))

    def test_host_last_served_is_none_for_an_unseen_host(self):
        records = gate.parse_service_records([job("studio-1", 1)])
        self.assertIsNone(gate.host_last_served(records, ["m1-"]))


class TestHostSilenceSeverity(unittest.TestCase):
    def test_the_shadow_default_cannot_fail_a_run_or_open_an_issue(self):
        records = ([job("m5-pulp-gate-01-1", 11)]
                   + busy_siblings("studio-11-", 9))
        findings = census(records)
        self.assertEqual([f.level for f in findings if f.kind == "host-silent"],
                         [gate.INFO])
        # The workflow branches on the exit code alone, and only ERROR moves it.
        self.assertFalse(any(f.level == gate.ERROR for f in findings))

    def test_promoting_the_knob_makes_it_an_error(self):
        records = ([job("m5-pulp-gate-01-1", 11)]
                   + busy_siblings("studio-11-", 9))
        findings = census(records, host_severity=gate.ERROR)
        self.assertEqual([f.level for f in findings if f.kind == "host-silent"],
                         [gate.ERROR])

    def test_info_findings_reach_the_report(self):
        records = ([job("m5-pulp-gate-01-1", 11)]
                   + busy_siblings("studio-11-", 9))
        report = gate.render(census(records))
        self.assertIn("INFO  [host-silent] m5", report)


class TestHostSilenceWiring(unittest.TestCase):
    def test_check_without_the_provider_runs_no_census(self):
        c = host_contract()
        before = gate.check(c, runners(), {}, [])
        self.assertEqual(kinds(before).count("host-last-served"), 0)
        self.assertEqual(kinds(before).count("host-unobserved"), 0)

    def test_check_with_the_provider_appends_the_census(self):
        c = host_contract()
        records = gate.parse_service_records(busy_siblings("studio-11-", 3))
        after = gate.check(c, runners(), {}, [], now=NOW,
                           service_records=gate.static_service_records(records))
        self.assertEqual(kinds(after).count("host-last-served"), 1)
        # Three unobserved lanes, not two hosts: m5 declares two prefixes.
        self.assertEqual(kinds(after).count("host-unobserved"), 3)

    def test_the_provider_is_handed_the_clock_the_verdict_is_judged_against(self):
        # One clock, not two. A provider that walks history bounds that walk by
        # a silence cutoff of its own, and the classifier then judges against
        # another: a lane proven non-silent by less than the walk's wall time
        # would be re-read as silent on the records the walk stopped fetching
        # because of that proof. Narrow, and in the one direction this rule
        # must never fire in, so the instant is threaded rather than re-read.
        c = host_contract()
        records = gate.parse_service_records(busy_siblings("studio-11-", 3))
        handed = []

        def provider(now):
            handed.append(now)
            return list(records), []

        gate.check(c, runners(), {}, [], now=NOW, service_records=provider)
        self.assertEqual(handed, [NOW])

    def test_a_caller_that_pins_nothing_still_hands_over_one_instant(self):
        # The default path cannot be told apart by a stamp (the two reads are
        # microseconds apart), so what is assertable is the shape: the provider
        # is handed a real tz-aware instant rather than None, exactly once.
        c = host_contract()
        handed = []

        def provider(now):
            handed.append(now)
            return [], []

        gate.check(c, runners(), {}, [], service_records=provider)
        self.assertEqual(len(handed), 1)
        self.assertIsInstance(handed[0], datetime)
        self.assertIsNotNone(handed[0].tzinfo)

    def test_the_live_path_hands_the_walk_the_clock_it_was_given(self):
        """The wiring tests above pin `check`'s side of the hop. This pins
        main()'s: the closure the live branch builds must pass its own `now`
        down to the walk, not let the walk read the clock again.

        Without this, deleting `now=now` from that one call fails OPEN. Every
        other test in this class drives `check` with a provider of its own, so
        the closure main() actually ships is exercised by none of them and the
        suite stays green while the two clocks come back.
        """
        pinned = datetime(2026, 4, 1, 9, 0, 0, tzinfo=timezone.utc)
        handed = []
        captured = {}

        def fake_check(*a, **k):
            # Positional, matching main(): contract, runners, variables,
            # evidence, workflows_dir, unread_scopes, queued_ages, provider.
            handed.append(a[7])
            a[7](pinned)
            return []

        def fake_fetch(repo, workflow, observation_hours, silence_hours,
                       max_runs, hosts, now=None):
            captured["now"] = now
            return [], []

        inventory = gate.RunnerInventory(runners=[], warnings=[],
                                         unread_scopes=[])
        with tempfile.TemporaryDirectory() as tmp:
            with mock.patch.object(gate, "fetch_runner_inventory",
                                   return_value=inventory), \
                 mock.patch.object(gate, "fetch_variables", return_value={}), \
                 mock.patch.object(gate, "fetch_service_records", fake_fetch), \
                 mock.patch.object(gate, "check", fake_check):
                gate.main(["--mode", "report",
                           "--workflows-dir", str(Path(tmp) / "none")])

        # The control for the assertion below: a `service_records=None` would
        # make `handed` empty and the clock assertion vacuously unreachable.
        self.assertEqual(len(handed), 1)
        self.assertEqual(captured["now"], pinned)

    def test_a_contract_without_hosts_runs_no_census(self):
        c = contract([])
        records = gate.parse_service_records(busy_siblings("studio-11-", 3))
        self.assertEqual(
            gate.check(c, runners(), {}, [], now=NOW,
                       service_records=gate.static_service_records(records)),
            [])


class TestServiceRecordFetch(unittest.TestCase):
    """The walk that replaces the 20-run cap, and its two bounds."""

    def setUp(self):
        # The walk now takes its instant from the caller, but these fixtures
        # still anchor on real time and pass `self.base` in explicitly: it keeps
        # every relative age in one place, and the tests that matter here are
        # about which pages get read, not about which clock was used. The two
        # tests that pin the clock itself hand over a frozen instant instead.
        self.base = datetime.now(timezone.utc)

    def at(self, hours):
        return ago(hours, self.base)

    def served(self, runner_name, hours):
        return job(runner_name, hours, base=self.base)

    def _api(self, pages, jobs_by_run, seen):
        def call(args):
            path = args[0]
            seen.append(path)
            if "/jobs" in path:
                run_id = int(path.split("/runs/")[1].split("/")[0])
                return {"jobs": jobs_by_run.get(run_id, [])}
            # "per_page=" also contains "page=", so the split has to be exact.
            page = int(path.split("&page=")[1].split("&")[0])
            return {"workflow_runs": pages.get(page, [])}
        return call

    def test_the_walk_filters_server_side_on_created(self):
        seen = []
        with mock.patch.object(gate, "_api", self._api({1: []}, {}, seen)):
            gate.fetch_service_records("o/r", "build.yml", 72, 6, 400, HOST_MAP)
        # A 20-run cap measured under an hour of history here, so the window
        # has to come from the server, not from a page size.
        self.assertIn("created=%3E%3D", seen[0])
        self.assertIn("/actions/workflows/build.yml/runs", seen[0])

    def test_the_walk_stops_once_every_host_has_served_recently(self):
        pages = {1: [
            {"id": 1, "created_at": self.at(1)},
            {"id": 2, "created_at": self.at(7)},
            {"id": 3, "created_at": self.at(9)},
        ]}
        jobs = {
            1: [self.served("studio-1", 1), self.served("m5-gate-1", 1),
                self.served("pulp-preamble-m5", 1)],
            2: [self.served("m1-gate-1", 2)],
            3: [self.served("studio-3", 9)],
        }
        seen = []
        with mock.patch.object(gate, "_api", self._api(pages, jobs, seen)):
            records, degraded = gate.fetch_service_records(
                "o/r", "build.yml", 72, 6, 400, HOST_MAP)
        self.assertEqual(degraded, [])
        self.assertNotIn("repos/o/r/actions/runs/3/jobs?per_page=100", seen)
        self.assertEqual(len(records), 4)

    def test_an_older_run_can_carry_a_newer_completion(self):
        # Runs are ordered by created_at; the predicate is over completed_at.
        # Run 3 was created 9h ago and its m1 job only completed 2h ago: a
        # long queue or a rerun, which keeps the original created_at. Stopping
        # at run 2 would read m1 as 7h silent while it served 2h ago, which is
        # a false fire in the exact direction this rule exists to avoid.
        pages = {1: [
            {"id": 1, "created_at": self.at(1)},
            {"id": 2, "created_at": self.at(7)},
            {"id": 3, "created_at": self.at(9)},
        ]}
        jobs = {
            1: [self.served("studio-1", 1), self.served("m5-gate-1", 1),
                self.served("pulp-preamble-m5", 1)],
            2: [self.served("m1-gate-1", 7)],
            3: [self.served("m1-gate-2", 2)],
        }
        seen = []
        with mock.patch.object(gate, "_api", self._api(pages, jobs, seen)):
            records, degraded = gate.fetch_service_records(
                "o/r", "build.yml", 72, 6, 400, HOST_MAP)
        self.assertEqual(degraded, [])
        self.assertIn("repos/o/r/actions/runs/3/jobs?per_page=100", seen)
        self.assertEqual(
            gate.host_last_served(records, ["m1-"]),
            gate._parse_ts(self.at(2)))

    def test_a_host_short_of_the_window_pays_the_whole_walk(self):
        # CONTROL for the test above, and the cost of the exact exit: when the
        # older run does NOT rescue m1, the walk cannot stop early. It reaches
        # the start of the window, reports a complete read, and m1 keeps the
        # old stamp that makes it silent. Identical pages, one changed job.
        pages = {1: [
            {"id": 1, "created_at": self.at(1)},
            {"id": 2, "created_at": self.at(7)},
            {"id": 3, "created_at": self.at(9)},
            {"id": 4, "created_at": self.at(400)},
        ]}
        jobs = {
            1: [self.served("studio-1", 1), self.served("m5-gate-1", 1),
                self.served("pulp-preamble-m5", 1)],
            2: [self.served("m1-gate-1", 7)],
            3: [self.served("m1-gate-2", 9)],
        }
        seen = []
        with mock.patch.object(gate, "_api", self._api(pages, jobs, seen)):
            records, degraded = gate.fetch_service_records(
                "o/r", "build.yml", 72, 6, 400, HOST_MAP)
        self.assertEqual(degraded, [])
        self.assertIn("repos/o/r/actions/runs/3/jobs?per_page=100", seen)
        self.assertEqual(
            gate.host_last_served(records, ["m1-"]),
            gate._parse_ts(self.at(7)))

    def test_a_host_still_missing_keeps_the_walk_going(self):
        # CONTROL for the early exit: the identical pages, minus m1's job.
        pages = {1: [
            {"id": 1, "created_at": self.at(1)},
            {"id": 2, "created_at": self.at(7)},
            {"id": 3, "created_at": self.at(9)},
        ], 2: []}
        jobs = {
            1: [self.served("studio-1", 1), self.served("m5-gate-1", 1),
                self.served("pulp-preamble-m5", 1)],
            2: [self.served("studio-2", 7)],
            3: [self.served("studio-3", 9)],
        }
        seen = []
        with mock.patch.object(gate, "_api", self._api(pages, jobs, seen)):
            gate.fetch_service_records("o/r", "build.yml", 72, 6, 400, HOST_MAP)
        self.assertIn("repos/o/r/actions/runs/3/jobs?per_page=100", seen)

    def test_a_run_older_than_the_window_ends_the_walk(self):
        pages = {1: [
            {"id": 1, "created_at": self.at(1)},
            {"id": 2, "created_at": self.at(400)},
        ]}
        jobs = {1: [self.served("studio-1", 1)]}
        seen = []
        with mock.patch.object(gate, "_api", self._api(pages, jobs, seen)):
            records, degraded = gate.fetch_service_records(
                "o/r", "build.yml", 72, 6, 400, HOST_MAP)
        # Reaching the start of the window is a COMPLETE read, not a truncated
        # one, so it must not report degraded and suppress every verdict.
        self.assertEqual(degraded, [])
        self.assertNotIn("repos/o/r/actions/runs/2/jobs?per_page=100", seen)

    def test_a_pinned_clock_bounds_the_window_not_the_wall_time(self):
        # The other half of the one-clock contract: the walk must derive its
        # window from the instant it was handed. A `now` accepted and then
        # ignored reads as wired while every cutoff still comes off the wall
        # clock, which is the defect being closed, not a fix for it.
        pinned = datetime(2026, 4, 1, 9, 0, 0, tzinfo=timezone.utc)
        seen = []
        with mock.patch.object(gate, "_api", self._api({1: []}, {}, seen)):
            gate.fetch_service_records(
                "o/r", "build.yml", 72, 6, 400, HOST_MAP, now=pinned)
        want = (pinned - timedelta(hours=72)).strftime("%Y-%m-%dT%H:%M:%SZ")
        self.assertIn("created=" + quote(">=" + want), seen[0])

    def test_a_fused_hosts_quiet_lane_holds_the_walk_open(self):
        # The defect the per-prefix bound closes, driven through the fetch the
        # way production runs it. m5 declares two prefixes: the persistent
        # `pulp-preamble-m5` runner served an hour ago, the `m5-` gate lane
        # only 8h ago on run 3. Proving m5 over the UNION lets the preamble
        # stop the walk at run 1, after which run 3 is never read and the
        # census reports the gate lane as having served nothing all window --
        # the one line the shadow week exists to read, wrong in the fused shape
        # it was added to instrument.
        pages = {1: [
            {"id": 1, "created_at": self.at(1)},
            {"id": 2, "created_at": self.at(7)},
            {"id": 3, "created_at": self.at(8)},
            {"id": 4, "created_at": self.at(400)},
        ]}
        jobs = {
            1: [self.served("studio-1", 1), self.served("pulp-preamble-m5", 1)],
            2: [self.served("m1-gate-1", 2)],
            3: [self.served("m5-gate-1", 8)],
        }
        seen = []
        with mock.patch.object(gate, "_api", self._api(pages, jobs, seen)):
            records, degraded = gate.fetch_service_records(
                "o/r", "build.yml", 72, 6, 400, HOST_MAP, now=self.base)
        self.assertEqual(degraded, [])
        self.assertIn("repos/o/r/actions/runs/3/jobs?per_page=100", seen)
        self.assertIn(
            "m5-: 1 job(s), last 480m ago",
            gate._lane_breakdown(records, HOST_MAP["m5"], self.base))

    def test_a_fused_hosts_two_served_lanes_still_stop_the_walk(self):
        # CONTROL for the test above: the identical pages with the gate lane's
        # job moved inside the silence window. Both m5 lanes and m1 are then
        # proven, so the walk stops and run 4 is never read: the per-prefix
        # bound costs the extra pages only while a declared lane is unproven.
        pages = {1: [
            {"id": 1, "created_at": self.at(1)},
            {"id": 2, "created_at": self.at(7)},
            {"id": 3, "created_at": self.at(8)},
            {"id": 4, "created_at": self.at(400)},
        ]}
        jobs = {
            1: [self.served("studio-1", 1), self.served("pulp-preamble-m5", 1),
                self.served("m5-gate-1", 1)],
            2: [self.served("m1-gate-1", 2)],
            3: [self.served("m5-gate-2", 8)],
        }
        seen = []
        with mock.patch.object(gate, "_api", self._api(pages, jobs, seen)):
            records, degraded = gate.fetch_service_records(
                "o/r", "build.yml", 72, 6, 400, HOST_MAP, now=self.base)
        self.assertEqual(degraded, [])
        self.assertNotIn("repos/o/r/actions/runs/3/jobs?per_page=100", seen)

    def test_a_fused_hosts_quiet_lane_holds_it_open_whichever_lane_is_quiet(self):
        """The mirror of the fusion test: the OTHER declared lane is the quiet one.

        Both tests read `for prefix in prefixes`, so both pass today. They are
        not redundant: a bound that walks only the first declared prefix still
        satisfies the test above, because there the quiet lane is `m5-`, which
        HOST_MAP lists first. Swapping which lane is quiet is what makes that
        narrowing fail, and the prefix order in the contract is incidental:
        nothing forbids a future edit from reordering the list.
        """
        pages = {1: [
            {"id": 1, "created_at": self.at(1)},
            {"id": 2, "created_at": self.at(7)},
            {"id": 3, "created_at": self.at(8)},
            {"id": 4, "created_at": self.at(400)},
        ]}
        jobs = {
            1: [self.served("studio-1", 1), self.served("m5-gate-1", 1)],
            2: [self.served("m1-gate-1", 2)],
            3: [self.served("pulp-preamble-m5", 8)],
        }
        seen = []
        with mock.patch.object(gate, "_api", self._api(pages, jobs, seen)):
            records, degraded = gate.fetch_service_records(
                "o/r", "build.yml", 72, 6, 400, HOST_MAP, now=self.base)
        self.assertEqual(degraded, [])
        self.assertIn("repos/o/r/actions/runs/3/jobs?per_page=100", seen)
        self.assertIn(
            "pulp-preamble-m5: 1 job(s), last 480m ago",
            gate._lane_breakdown(records, HOST_MAP["m5"], self.base))

    def test_hitting_the_run_cap_reports_degraded(self):
        pages = {1: [{"id": i, "created_at": self.at(1)} for i in range(1, 6)]}
        jobs = {i: [self.served("studio-1", 1)] for i in range(1, 6)}
        seen = []
        with mock.patch.object(gate, "_api", self._api(pages, jobs, seen)):
            records, degraded = gate.fetch_service_records(
                "o/r", "build.yml", 72, 6, 2, HOST_MAP)
        self.assertEqual(len(degraded), 1)
        self.assertIn("2-run cap", degraded[0])

    def test_a_failed_jobs_page_is_reported_not_swallowed(self):
        pages = {1: [{"id": 1, "created_at": self.at(1)},
                     {"id": 2, "created_at": self.at(400)}]}

        def call(args):
            if "/jobs" in args[0]:
                raise subprocess.CalledProcessError(1, "gh")
            page = int(args[0].split("&page=")[1].split("&")[0])
            return {"workflow_runs": pages.get(page, [])}

        with mock.patch.object(gate, "_api", call):
            records, degraded = gate.fetch_service_records(
                "o/r", "build.yml", 72, 6, 400, HOST_MAP)
        self.assertEqual(records, [])
        self.assertEqual(degraded, ["jobs for run 1 could not be read"])

    def test_an_unreadable_run_page_is_reported_not_swallowed(self):
        def call(args):
            raise subprocess.CalledProcessError(1, "gh")

        with mock.patch.object(gate, "_api", call):
            records, degraded = gate.fetch_service_records(
                "o/r", "build.yml", 72, 6, 400, HOST_MAP)
        self.assertEqual(records, [])
        self.assertEqual(degraded, ["run page 1 of build.yml could not be read"])


class TestShippedHostsBlock(unittest.TestCase):
    def setUp(self):
        self.c = gate.load_contract(HERE / "runner_topology.json")

    def test_the_shipped_map_declares_the_three_fleet_hosts(self):
        self.assertEqual(sorted(self.c.hosts), ["m1", "m3", "m5"])

    def test_m5_maps_only_the_prefix_that_can_still_serve(self):
        # m5 also hosted the persistent `pulp-preamble-m5` runner, and
        # declaring it was correct while it served. Its registration was
        # deleted 2026-09-12 and both preamble lanes were contracted to
        # github-hosted in the same change, so the prefix can never serve
        # again. The walk bound is per prefix, so a retired prefix holds
        # every sweep open for the whole observation window -- measured at
        # 383 API calls and 785s -- and would report a permanent silence for
        # an intended state once this block leaves shadow mode. Re-declaring
        # it means restoring the runner AND reversing that lane contract.
        self.assertEqual(self.c.hosts["m5"], ["m5-"])
        self.assertNotIn("pulp-preamble-m5", self.c.hosts["m5"])

    def test_why_notes_are_not_parsed_as_hosts(self):
        for key in self.c.hosts:
            self.assertFalse(key.startswith("_"))

    def test_the_shipped_thresholds_are_the_reviewed_values(self):
        self.assertEqual(self.c.host_silence_hours, 6)
        self.assertEqual(self.c.host_demand_min_jobs, 5)

    def test_the_observation_window_is_bounded_well_below_the_lane_lookback(self):
        # service_evidence.lookback_hours is 720, which is right for a lane
        # that fires per release and would cost thousands of job calls here.
        self.assertLess(self.c.host_observation_hours, self.c.lookback_hours)
        self.assertGreater(self.c.host_observation_hours,
                           self.c.host_silence_hours)

    def test_the_shipped_severity_is_still_shadow_mode(self):
        # Promotion to "error" is a reviewed edit of the contract, the
        # workflow, and this assertion together, and it must not land before
        # the operator notification path is confirmed.
        self.assertEqual(self.c.host_severity, gate.INFO)


if __name__ == "__main__":
    unittest.main()
