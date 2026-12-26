#!/usr/bin/env python3
"""Focused regression tests for deterministic Modular generation repairs."""

from __future__ import annotations

import os
import sys
import unittest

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
    def test_identity_repair_shortlist_respects_closed_refinement_set(self):
        inventory_data = inventory()
        inventory_data["Baseline"] = {"modules": {
            "VCO": inventory_data["Fundamental"]["modules"]["VCO"]}}
        allowed = patch.identity_repair_allowed_pairs(
            inventory_data, {"modules": []}, inventory_data,
            {("Fundamental", "VCO")})
        self.assertEqual(allowed, {("Fundamental", "VCO")})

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

    def test_physical_target_missing_on_current_owner_does_not_hide_candidate(self):
        inv = inventory()
        inv["Fundamental"]["modules"]["VCO"]["params"] = []
        inv["ForgeModular"]["modules"]["VCO"]["params"] = [
            {"id": 2, "name": "Frequency", "unit": "V",
             "min": -4.0, "max": 4.0}]
        graph = {"modules": [{
                    "id": 1, "plugin": "Fundamental", "model": "VCO",
                    "params": [{"id": 2, "physical": 1.0, "unit": "V"}],
                }], "cables": []}
        repairs = patch.repair_ambiguous_installed_module_identities(
            graph, inv, set(), {"Core", "Fundamental", "ForgeModular"})
        self.assertEqual(graph["modules"][0]["plugin"], "ForgeModular")
        self.assertEqual(len(repairs), 1)

    def test_protected_exact_destination_is_removed_before_tie(self):
        inv = inventory()
        inv["ForgeModular"]["modules"]["VCO"]["params"] = [
            {"id": 2, "name": "Frequency", "min": -4.0, "max": 4.0}]
        graph = {"modules": [module(1, "Core", "VCO", [(2, 0.0)])],
                 "cables": []}
        repairs = patch.repair_ambiguous_installed_module_identities(
            graph, inv, set(), {"Core", "Fundamental", "ForgeModular"},
            allowed_identities={("Fundamental", "VCO"),
                                ("ForgeModular", "VCO")},
            protected_destinations={("Fundamental", "VCO")})
        self.assertEqual(graph["modules"][0]["plugin"], "ForgeModular")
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


if __name__ == "__main__":
    unittest.main(verbosity=2)
