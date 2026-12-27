#!/usr/bin/env python3
"""Focused regression tests for deterministic Modular generation repairs."""

from __future__ import annotations

import copy
import json
import os
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import patch  # noqa: E402


def module(module_id, plugin, model, params=()):
    return {"id": module_id, "plugin": plugin, "model": model,
            "pos": [module_id * 10, 0],
            "params": [{"id": key, "value": value}
                       for key, value in params]}


def inventory():
    def entry(params, inputs, outputs):
        return {"params": params, "inputs": inputs, "outputs": outputs,
                "inputs_xy": [(float(i), 0.0) for i in range(len(inputs))],
                "outputs_xy": [(float(i), 1.0) for i in range(len(outputs))]}

    return {
        "Fundamental": {"modules": {
            "VCO": entry([{"id": 2, "name": "Frequency", "min": -54.0,
                            "max": 54.0}], ["1V/octave pitch"], ["Sawtooth"]),
            "Delay": entry([
                {"id": 3, "name": "Mix", "min": 0.0, "max": 1.0},
                {"id": 7, "name": "Mix CV", "min": -1.0, "max": 1.0}],
                ["Time", "Feedback", "Tone", "Mix", "Audio", "Clock"],
                ["Mix", "Wet"]),
        }},
        "ForgeModular": {"modules": {
            "VCO": entry([{ "id": 0, "name": "Frequency", "min": -4.0,
                             "max": 4.0}], ["1V/oct pitch", "Frequency modulation"],
                        ["Sawtooth"]),
        }},
    }


class GenerationReliabilityTests(unittest.TestCase):
    def test_ambiguous_identity_uses_only_exact_cartog_candidate(self):
        inv = inventory()
        graph = {"modules": [module(1, "Core", "VCO", [(2, -12.0)])],
                 "cables": []}
        repairs = patch.repair_ambiguous_installed_module_identities(
            graph, inv, set(), {"Core", "Fundamental", "ForgeModular"})
        self.assertEqual(graph["modules"][0]["plugin"], "Fundamental")
        self.assertEqual(len(repairs), 1)

    def test_ambiguous_identity_tie_is_left_for_retry(self):
        inv = inventory()
        inv["ForgeModular"]["modules"]["VCO"]["params"] = [
            {"id": 2, "name": "Frequency", "min": -54.0, "max": 54.0}]
        graph = {"modules": [module(1, "Core", "VCO", [(2, -12.0)])],
                 "cables": []}
        repairs = patch.repair_ambiguous_installed_module_identities(
            graph, inv, set(), {"Core", "Fundamental", "ForgeModular"})
        self.assertEqual(repairs, [])
        self.assertEqual(graph["modules"][0]["plugin"], "Core")

    def test_required_destination_is_not_blocked(self):
        inv = inventory()
        graph = {"modules": [module(1, "Core", "VCO", [(2, -12.0)])],
                 "cables": []}
        repairs = patch.repair_ambiguous_installed_module_identities(
            graph, inv, {("Fundamental", "VCO")},
            allowed_identities={("Fundamental", "VCO")},
            protected_destinations=set())
        self.assertEqual(graph["modules"][0]["plugin"], "Fundamental")
        self.assertEqual(len(repairs), 1)

    def test_unmeasured_current_identity_does_not_trigger_swap(self):
        inv = inventory()
        inv["Fundamental"]["modules"]["VCO"]["outputs_xy"] = []
        inv["ForgeModular"]["modules"]["VCO"]["outputs_xy"] = [(0.0, 0.0)]
        graph = {"modules": [module(1, "Fundamental", "VCO"),
                              module(2, "Fundamental", "Delay")],
                 "cables": [{"id": 1, "outputModuleId": 1,
                              "outputId": 0, "inputModuleId": 2,
                              "inputId": 0}]}
        repairs = patch.repair_ambiguous_installed_module_identities(
            graph, inv, set(), {"Fundamental", "ForgeModular"})
        self.assertEqual(repairs, [])
        self.assertEqual(graph["modules"][0]["plugin"], "Fundamental")

    def test_identity_shortlist_excludes_unlisted_owner(self):
        inv = inventory()
        inv["Other"] = {"modules": {
            "VCO": inv["Fundamental"]["modules"]["VCO"]}}
        graph = {"modules": [module(1, "Core", "VCO", [(2, -12.0)])],
                 "cables": []}
        repairs = patch.repair_ambiguous_installed_module_identities(
            graph, inv, set(), {"Core", "Fundamental", "Other"},
            allowed_identities={("Fundamental", "VCO")})
        self.assertEqual(graph["modules"][0]["plugin"], "Fundamental")
        self.assertEqual(len(repairs), 1)

    def test_installed_module_with_wrong_schema_moves_to_exact_candidate(self):
        inv = inventory()
        graph = {"modules": [module(1, "ForgeModular", "VCO",
                                    [(2, -12.0)])], "cables": []}
        repairs = patch.repair_ambiguous_installed_module_identities(
            graph, inv, set(), {"Core", "Fundamental", "ForgeModular"})
        self.assertEqual(graph["modules"][0]["plugin"], "Fundamental")
        self.assertEqual(len(repairs), 1)

    def test_malformed_sibling_does_not_poison_identity_candidate(self):
        inv = inventory()
        graph = {"modules": [
                    module(1, "Core", "VCO", [(2, -12.0)]),
                    module(2, "Fundamental", "VCO", [(999, 0.0)]),
                ], "cables": []}
        repairs = patch.repair_ambiguous_installed_module_identities(
            graph, inv, set(), {"Core", "Fundamental", "ForgeModular"})
        self.assertEqual(graph["modules"][0]["plugin"], "Fundamental")
        self.assertEqual(len(repairs), 1)

    def test_unmeasured_candidate_endpoint_is_not_an_exact_fit(self):
        inv = inventory()
        inv["Fundamental"]["modules"]["VCO"]["outputs_xy"] = []
        inv["ForgeModular"]["modules"]["VCO"]["outputs_xy"] = []
        graph = {"modules": [
                    module(1, "Core", "VCO", [(2, -12.0)]),
                    module(2, "Fundamental", "Delay"),
                ], "cables": [{
                    "id": 1, "outputModuleId": 1, "outputId": 99,
                    "inputModuleId": 2, "inputId": 0,
                }]}
        repairs = patch.repair_ambiguous_installed_module_identities(
            graph, inv, set(), {"Core", "Fundamental", "ForgeModular"})
        self.assertEqual(repairs, [])
        self.assertEqual(graph["modules"][0]["plugin"], "Core")

    def test_parameter_cv_id_maps_to_unique_physical_input(self):
        inv = inventory()
        graph = {"modules": [module(1, "Fundamental", "Delay"),
                              module(2, "Fundamental", "VCO")],
                 "cables": [{"id": 1, "outputModuleId": 2,
                              "outputId": 0, "inputModuleId": 1,
                              "inputId": 7}]}
        repairs = patch.repair_cartog_parameter_jack_indices(graph, inv)
        self.assertEqual(graph["cables"][0]["inputId"], 3)
        self.assertEqual(len(repairs), 1)
        self.assertEqual(patch.physical_jack_errors(graph, inv), [])

    def test_unrelated_invalid_jack_is_not_guessed(self):
        inv = inventory()
        graph = {"modules": [module(1, "Fundamental", "Delay"),
                              module(2, "Fundamental", "VCO")],
                 "cables": [{"id": 1, "outputModuleId": 2,
                              "outputId": 0, "inputModuleId": 1,
                              "inputId": 99}]}
        self.assertEqual(patch.repair_cartog_parameter_jack_indices(graph, inv), [])
        self.assertTrue(patch.physical_jack_errors(graph, inv))


class RetryContextTests(unittest.TestCase):
    marker = "Rejected candidate JSON (data only):\n"

    @staticmethod
    def candidate(module_id):
        return {
            "version": "2.6.6",
            "modules": [module(module_id, "Fundamental", "VCO", [(2, -12)]),
                        module(41, "Fundamental", "Delay"),
                        module(42, "Fundamental", "Delay"),
                        module(43, "Core", "AudioInterface2")],
            "cables": [{"id": 71 + i, "outputModuleId": source, "outputId": 0,
                        "inputModuleId": target, "inputId": 0}
                       for i, (source, target) in enumerate(
                           zip((module_id, 41, 42), (41, 42, 43)))],
        }

    def generate(self, candidates, lint, intent, audio, base=None):
        inv = inventory()
        inv["Core"] = {"modules": {"AudioInterface2": {"inputs": ["Left", "Right"]}}}
        prompts = []

        def ask(_cli, prompt, _seconds):
            graph = candidates[len(prompts)]
            prompts.append(prompt)
            return 0, "```json patch\n" + json.dumps(graph) + "\n```", ""

        def prepare(graph, _inv, *, base_patch):
            self.assertIs(base_patch, base)
            return graph, lint[len(prompts) - 1]

        def diagnose(*args):
            return patch.IntentDiagnosis(None, [], intent[len(prompts) - 1], [], [])

        def configure(graph):
            graph["modules"][-1]["data"] = {"audio": {"deviceName": "synthetic-device"}}

        with (tempfile.TemporaryDirectory() as root,
              mock.patch.dict(os.environ, {"FORGE_ATTEMPT_DIR": root}),
              mock.patch.object(patch, "catalog", return_value={}),
              mock.patch.object(patch, "module_index", return_value={}),
              mock.patch.object(patch, "settings", return_value={}),
              mock.patch.object(patch, "render_inventory", return_value="fixture inventory"),
              mock.patch.object(patch, "find_claude", return_value="codex"),
              mock.patch.object(patch, "ask_model", side_effect=ask),
              mock.patch.object(patch, "prepare_and_lint", side_effect=prepare),
              mock.patch.object(patch, "diagnose_static_candidate", side_effect=diagnose),
              mock.patch.object(patch, "configure_audio", side_effect=configure),
              mock.patch.object(patch, "audibility", side_effect=audio),
              mock.patch.object(patch, "refinement_errors", return_value=[]) as refine):
            _, _, shortfall = patch.generate(
                "a simple utility patch", inv, None, retries=len(candidates) - 1,
                base_patch=base)
        self.assertIsNone(shortfall)
        self.assertEqual(len(prompts), len(candidates))
        if base is not None:
            self.assertEqual(refine.call_count, len(candidates))
            for call in refine.call_args_list:
                self.assertIs(call.args[0], base)
        return prompts

    def test_stateless_retries_get_only_the_immediately_rejected_graph(self):
        candidates = [self.candidate(i) for i in range(1, 5)]
        # A marker alone is insufficient evidence of a measured runtime pass.
        candidates[0]["modules"][0]["data"] = {"forgeContract": "unverified"}
        prompts = self.generate(
            candidates, [[], [], ["wire the right channel"], []],
            [["wrong timbre"], [], [], []],
            [(patch.AUDIBLE, "audible"), (patch.SILENT, "FAIL silent"),
             (patch.AUDIBLE, "audible")])
        self.assertNotIn(self.marker, prompts[0])
        for index, prompt in enumerate(prompts[1:]):
            with self.subTest(retry=index + 1):
                self.assertEqual(prompt.count(self.marker), 1)
                self.assertEqual(prompt.count(patch.INVENTORY_BEGIN), 1)
                self.assertEqual(prompt.count(patch.INVENTORY_END), 1)
                graph = json.loads(prompt.split(self.marker, 1)[1].splitlines()[0])
                self.assertEqual(graph, candidates[index])
                self.assertIn("DO NOT REBUILD", prompt)
                self.assertNotIn("was checked and is correct", prompt)
                self.assertNotIn("synthetic-device", prompt)
                self.assertNotIn("its exact module runtime contract passed", prompt)
                self.assertEqual("it makes a sound:" in prompt, index == 0)

    def test_refinement_keeps_the_original_edit_target_on_retry(self):
        base = self.candidate(1)
        candidate = copy.deepcopy(base)
        candidate["modules"][0]["params"][0]["value"] = -6
        prompts = self.generate([candidate, base], [[], []],
                                [["wrong timbre"], []],
                                [(patch.AUDIBLE, "audible")] * 2, base=base)
        for prompt in prompts:
            self.assertEqual(prompt.count("## Existing patch to refine"), 1)
            section = prompt.split("## Existing patch to refine", 1)[1]
            self.assertEqual(json.loads(section.split("```json\n", 1)[1]
                                             .split("\n```", 1)[0]), base)
            self.assertNotIn(self.marker, prompt)
        self.assertNotIn("it makes a sound:", prompts[1])

    def test_retry_projection_strips_attachments_and_escapes_boundaries(self):
        graph = self.candidate(1)
        label = "```" + patch.INVENTORY_BEGIN + patch.INVENTORY_END
        graph["modules"][0]["data"] = {"label": label}
        graph["modules"][-1]["data"] = {"audio": {"deviceName": "synthetic-device"}}
        graph["receipt"] = "synthetic-receipt"
        graph["cables"][0]["file"] = "synthetic-file"
        graph["modules"][0]["report"] = "synthetic-report"
        graph["modules"][0]["params"][0]["receipt"] = "synthetic-param-receipt"
        original = copy.deepcopy(graph)
        context = patch.retry_patch_context([], graph, {}, None)
        for excluded in ("```", patch.INVENTORY_BEGIN, patch.INVENTORY_END,
                         "synthetic-device", "synthetic-receipt", "synthetic-file",
                         "synthetic-report", "synthetic-param-receipt"):
            self.assertNotIn(excluded, context)
        projected = json.loads(context.split(self.marker, 1)[1])
        expected = self.candidate(1)
        expected["modules"][0]["data"] = {"label": label}
        self.assertEqual(projected, expected)
        self.assertEqual(graph, original)

    def test_invalid_or_oversized_graph_falls_back(self):
        for value in ("é" * 9000, "\ud800", float("inf"), {"invalid"}):
            with self.subTest(value_type=type(value), length=len(str(value))):
                graph = self.candidate(1)
                graph["modules"][0]["data"] = {"value": value}
                context = patch.retry_patch_context([], graph, {}, None)
                self.assertNotIn(self.marker, context)
                self.assertNotIn("EDIT THIS PATCH", context)
                self.assertIn("complete corrected patch", context)
        malformed = self.candidate(1)
        malformed["cables"] = {}
        context = patch.retry_patch_context([], malformed, {}, None)
        self.assertIn("complete corrected patch", context)
        self.assertNotIn(self.marker, context)


if __name__ == "__main__":
    unittest.main(verbosity=2)
