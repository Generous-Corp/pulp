#!/usr/bin/env python3
"""Offline regression tests for the measured Fundamental LFO Offset switch."""
from __future__ import annotations

import copy
import math
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import patch  # noqa: E402


def inventory(version: str = "2.6.4") -> dict:
    spec = {"id": 0, "name": "Offset", "min": 0, "max": 1,
            "default": 1}
    return {
        "Fundamental": {
            "version": version,
            "modules": {
                "LFO": {"params": [copy.deepcopy(spec)]},
                "LFO2": {"params": [copy.deepcopy(spec)]},
            },
        },
        "Other": {
            "version": "2.6.4",
            "modules": {"OtherLFO": {"params": [copy.deepcopy(spec)]}},
        },
    }


def graph(value: object = 0.5) -> dict:
    return {
        "modules": [
            {"id": index, "plugin": "Fundamental",
             "model": ("LFO", "LFO2")[index % 2],
             "params": [{"id": 0, "value": value}]}
            for index in range(4)
        ],
        "cables": [
            {"id": 1, "outputModuleId": 0, "outputId": 0,
             "inputModuleId": 1, "inputId": 0},
        ],
    }


class LfoOffsetSwitchTests(unittest.TestCase):
    def test_fresh_graph_normalizes_both_measured_models(self) -> None:
        candidate = graph()
        before_cables = copy.deepcopy(candidate["cables"])

        changes = patch.repair_measured_lfo_offset_switches(
            candidate, inventory())

        self.assertEqual(len(changes), 4)
        self.assertEqual(
            [module["params"][0]["value"] for module in candidate["modules"]],
            [1, 1, 1, 1],
        )
        self.assertEqual(candidate["cables"], before_cables)

    def test_float32_half_up_boundaries_are_used(self) -> None:
        values = [0.4999999, 0.5, 0.5000001]
        candidate = {
            "modules": [
                {"id": index, "plugin": "Fundamental", "model": "LFO",
                 "params": [{"id": 0, "value": value}]}
                for index, value in enumerate(values)
            ],
            "cables": [],
        }

        patch.repair_measured_lfo_offset_switches(candidate, inventory())

        expected = [
            int(struct.unpack("f", struct.pack("f", value))[0] >= 0.5)
            for value in values
        ]
        self.assertEqual(
            [module["params"][0]["value"] for module in candidate["modules"]],
            expected,
        )
        self.assertEqual(expected, [0, 1, 1])

    def test_exact_evidence_and_fresh_valid_input_are_required(self) -> None:
        base = {"id": 1, "plugin": "Fundamental", "model": "LFO",
                "params": [{"id": 0, "value": 0.5}]}
        exclusions = [
            ("version", "2.6.5"),
            ("name", "Offset CV"),
            ("min", -1),
            ("max", 2),
            ("default", 0),
        ]
        for field, value in exclusions:
            with self.subTest(field=field):
                inv = inventory()
                target = inv["Fundamental"] if field == "version" \
                    else inv["Fundamental"]["modules"]["LFO"]["params"][0]
                target[field] = value
                candidate = {"modules": [copy.deepcopy(base)], "cables": []}
                self.assertEqual(
                    patch.repair_measured_lfo_offset_switches(candidate, inv), [])
                self.assertEqual(candidate["modules"][0], base)

        other_slug = {"modules": [
            {"id": 1, "plugin": "Other", "model": "OtherLFO",
             "params": [{"id": 0, "value": 0.5}]},
        ], "cables": []}
        self.assertEqual(
            patch.repair_measured_lfo_offset_switches(other_slug, inventory()), [])
        self.assertEqual(other_slug["modules"][0]["params"][0]["value"], 0.5)

        for value in (-1, 1.01, True, float("nan"), "0.5", None, 0, 1):
            with self.subTest(value=value):
                candidate = {"modules": [copy.deepcopy(base)], "cables": []}
                candidate["modules"][0]["params"][0]["value"] = value
                self.assertEqual(
                    patch.repair_measured_lfo_offset_switches(
                        candidate, inventory()), [])
                actual = candidate["modules"][0]["params"][0]["value"]
                if isinstance(value, float) and math.isnan(value):
                    self.assertTrue(math.isnan(actual))
                else:
                    self.assertEqual(actual, value)

        for extra in ({"unit": "V"}, {"physical": 0.5}):
            candidate = {"modules": [copy.deepcopy(base)], "cables": []}
            candidate["modules"][0]["params"][0].update(extra)
            self.assertEqual(
                patch.repair_measured_lfo_offset_switches(candidate, inventory()),
                [],
            )

    def test_identity_repair_precedes_exact_switch_measurement(self) -> None:
        candidate = graph()
        candidate["modules"][0]["plugin"] = "FundamentaI"
        inv = inventory()
        patch.repair_unique_installed_module_identities(
            candidate, inv, allowed_plugins={"Fundamental"})

        self.assertEqual(candidate["modules"][0]["plugin"], "Fundamental")
        patch.repair_measured_lfo_offset_switches(candidate, inv)
        self.assertEqual(candidate["modules"][0]["params"][0]["value"], 1)

    def test_refinement_base_is_unchanged(self) -> None:
        base = graph(0.5)
        candidate = copy.deepcopy(base)
        original_base = copy.deepcopy(base)

        changes = patch.repair_measured_lfo_offset_switches(
            candidate, inventory(), fresh_generation=False)

        self.assertEqual(changes, [])
        self.assertEqual(candidate, base)
        self.assertEqual(base, original_base)


def check_lfo_offset_switch() -> tuple[int, int]:
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(
        LfoOffsetSwitchTests)
    result = unittest.TextTestRunner(verbosity=0).run(suite)
    return int(not result.wasSuccessful()), result.testsRun


if __name__ == "__main__":
    unittest.main()
