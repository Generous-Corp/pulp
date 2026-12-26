#!/usr/bin/env python3
"""Zero-provider replay contract for generated Rack patches."""

from __future__ import annotations

import json
import os
import pathlib
import sys
import tempfile
import unittest
from unittest import mock

HERE = pathlib.Path(__file__).resolve().parent
SILENT_OUTPUT_FIXTURE = HERE / "test_fixtures/silent-live-output"
sys.path.insert(0, str(HERE))

import patch  # noqa: E402


class PatchResponseReplay(unittest.TestCase):
    @staticmethod
    def _response(document):
        return ("```json patch\n" + json.dumps(document) + "\n```\n"
                "```json why\n{}\n```\n")

    def test_unusable_evidence_root_fails_before_provider_resolution(self):
        with tempfile.TemporaryDirectory() as root:
            blocked = pathlib.Path(root) / "not-a-directory"
            blocked.write_text("occupied", encoding="utf-8")
            with mock.patch.dict(
                    os.environ, {"FORGE_ATTEMPT_DIR": str(blocked)}), \
                    mock.patch.object(
                        patch, "find_claude",
                        side_effect=AssertionError("provider resolution is forbidden")):
                with self.assertRaisesRegex(
                        RuntimeError, "cannot reserve a generation evidence"):
                    patch.generate("a simple utility patch", {}, None, retries=0)

    def test_saved_response_runs_normal_gates_without_provider_resolution(self):
        document = {"version": "2.6.6", "modules": [], "cables": []}
        notes = {"purpose": "replay wiring"}
        for label in ("json patch", "json", "json\npatch"):
            with self.subTest(label=label):
                # A split why block before the patch must not be read as a
                # generic unlabelled patch block.
                response = (f"```json\nwhy\n{json.dumps(notes)}\n```\n"
                            f"```{label}\n{json.dumps(document)}\n```\n")
                self._assert_saved_response(response, document, notes)

    def _assert_saved_response(self, response_text, document, notes):
        with tempfile.TemporaryDirectory() as root:
            response = pathlib.Path(root) / "response.txt"
            response.write_text(response_text, encoding="utf-8")
            with mock.patch.dict(os.environ, {"FORGE_ATTEMPT_DIR": root}), \
                    mock.patch.object(
                        patch, "find_claude",
                        side_effect=AssertionError("provider resolution is forbidden")), \
                    mock.patch.object(
                        patch, "prepare_and_lint",
                        side_effect=lambda value, _inventory, **_: (value, [])), \
                    mock.patch.object(patch, "configure_audio", return_value=None), \
                    mock.patch.object(
                        patch, "audibility", return_value=(patch.AUDIBLE, "audible")):
                got, why, shortfall = patch.generate(
                    "a simple utility patch", {}, None, retries=9,
                    response_file=str(response))

            self.assertEqual(document, got)
            self.assertEqual(notes, why)
            self.assertIsNone(shortfall)
            retained = pathlib.Path(root) / "attempt01-model-response.txt"
            self.assertEqual(response_text, retained.read_text(encoding="utf-8"))

    def test_malformed_response_reports_reason_without_running_audio(self):
        responses = [
            ("```json\npatch\n{oops}\n```\n", "not valid JSON"),
            ("```json patch\n[]\n```\n", "must contain a JSON object"),
        ]
        for body, reason in responses:
            with self.subTest(reason=reason), tempfile.TemporaryDirectory() as root:
                response = pathlib.Path(root) / "response.txt"
                response.write_text(body, encoding="utf-8")
                with mock.patch.dict(os.environ, {"FORGE_ATTEMPT_DIR": root}), \
                        mock.patch.object(patch, "audibility") as audio:
                    with self.assertRaisesRegex(
                            SystemExit, rf"gave up after 1 attempts\s+.*{reason}"):
                        patch.generate("a simple utility patch", {}, None,
                                       response_file=str(response))
                audio.assert_not_called()

    def test_saved_response_invalid_identity_reports_contract_before_repair(self):
        # The truthy scalar cables value reaches every repair loop if the
        # identity contract is moved after repair; the module makes candidate
        # scoring run before that loop fails. The saved response must instead
        # produce the normal array diagnostic and never reach audio setup.
        document = {"version": "2.6.6",
                    "modules": [{"id": 1, "plugin": "Core", "model": "VCO"}],
                    "cables": 1}
        with tempfile.TemporaryDirectory() as root:
            response = pathlib.Path(root) / "response.txt"
            response.write_text(self._response(document), encoding="utf-8")
            with mock.patch.dict(os.environ, {"FORGE_ATTEMPT_DIR": root}), \
                    mock.patch.object(patch, "audibility") as audio:
                with self.assertRaisesRegex(SystemExit, r"gave up after 1 attempts"):
                    patch.generate("a simple utility patch", {}, None,
                                   retries=0, response_file=str(response))
            audio.assert_not_called()
            evidence = "\n".join(path.read_text(encoding="utf-8")
                                   for path in pathlib.Path(root).glob("*.txt"))
            self.assertIn("patch cables must be a JSON array", evidence)

    def test_retained_m5_response_repairs_silence_without_provider_call(self):
        final_patch = json.loads(
            (SILENT_OUTPUT_FIXTURE / "unfinished.vcv").read_text(encoding="utf-8"))
        silent_report = (SILENT_OUTPUT_FIXTURE / "gate-report.txt").read_text(encoding="utf-8")
        inventory = {
            "AudibleInstruments": {"name": "Audible Instruments", "modules": {"Tides2": {
                "name": "Tidal Modulator 2",
                "outputs": ["Channel 1", "Channel 2", "Channel 3", "Channel 4"],
                "roles_out": ["Audio", "Audio", "Audio", "Audio"],
            }}},
            "Core": {"name": "Core", "modules": {"AudioInterface2": {
                "name": "Audio 2",
                "inputs": ["Left", "Right"], "roles_in": ["Audio", "Audio"],
            }}},
        }
        measured = []

        def gate(candidate, checkpoints=None):
            output = next(cable["outputId"] for cable in candidate["cables"]
                          if cable["id"] == 6)
            measured.append(output)
            return ((patch.SILENT, silent_report) if output == 0 else
                    (patch.AUDIBLE, "patch gate passed"))

        with tempfile.TemporaryDirectory() as root, \
                mock.patch.dict(os.environ, {"FORGE_ATTEMPT_DIR": root}), \
                mock.patch.object(
                    patch, "find_claude",
                    side_effect=AssertionError("provider resolution is forbidden")), \
                mock.patch.object(
                    patch, "prepare_and_lint",
                    side_effect=lambda *_args, **_kwargs: (final_patch, [])), \
                mock.patch.object(patch, "configure_audio", return_value=None), \
                mock.patch.object(patch, "audibility", side_effect=gate):
            got, _, shortfall = patch.generate(
                "a simple utility patch", inventory, None, retries=0,
                response_file=str(
                    SILENT_OUTPUT_FIXTURE / "attempt01-model-response.txt"))

        self.assertEqual([0, 1], measured)
        self.assertEqual(1, next(cable["outputId"] for cable in got["cables"]
                                 if cable["id"] == 6))
        self.assertIsNone(shortfall)

    def test_saved_response_refines_the_immutable_base_in_one_call(self):
        base = {"version": "2.6.6", "modules": [
            {"id": 1, "plugin": "Maker", "model": "Clock",
             "params": [{"id": 0, "value": 1.0}]},
            {"id": 2, "plugin": "Maker", "model": "Voice",
             "params": [{"id": 0, "value": 0.5}]},
            {"id": 3, "plugin": "Core", "model": "AudioInterface2"},
        ], "cables": []}
        candidate = json.loads(json.dumps(base))
        candidate["modules"][1]["params"][0]["value"] = 0.25
        inventory = {
            "Maker": {"name": "Maker", "modules": {
                "Clock": {"name": "Clock"}, "Voice": {"name": "Voice"}}},
            "Core": {"name": "Core", "modules": {
                "AudioInterface2": {"name": "Audio 2"}}},
        }
        with tempfile.TemporaryDirectory() as root:
            response = pathlib.Path(root) / "response.txt"
            response.write_text(self._response(candidate), encoding="utf-8")
            with mock.patch.dict(os.environ, {"FORGE_ATTEMPT_DIR": root}), \
                    mock.patch.object(
                        patch, "find_claude",
                        side_effect=AssertionError("provider resolution is forbidden")), \
                    mock.patch.object(
                        patch, "prepare_and_lint",
                        side_effect=lambda value, _inventory, **_: (value, [])), \
                    mock.patch.object(patch, "configure_audio", return_value=None), \
                    mock.patch.object(
                        patch, "audibility",
                        return_value=(patch.AUDIBLE, "audible")):
                got, _, shortfall = patch.generate(
                    "make the voice darker", inventory, None, retries=0,
                    response_file=str(response), base_patch=base)
        self.assertEqual(candidate, got)
        self.assertEqual(0.5, base["modules"][1]["params"][0]["value"])
        self.assertIsNone(shortfall)

    def test_saved_response_cannot_fake_refinement_with_no_change(self):
        base = {"version": "2.6.6", "modules": [
            {"id": 1, "plugin": "Maker", "model": "Clock"},
            {"id": 2, "plugin": "Maker", "model": "Voice"},
            {"id": 3, "plugin": "Core", "model": "AudioInterface2"},
        ], "cables": []}
        inventory = {
            "Maker": {"name": "Maker", "modules": {
                "Clock": {"name": "Clock"}, "Voice": {"name": "Voice"}}},
            "Core": {"name": "Core", "modules": {
                "AudioInterface2": {"name": "Audio 2"}}},
        }
        with tempfile.TemporaryDirectory() as root:
            response = pathlib.Path(root) / "response.txt"
            response.write_text(self._response(base), encoding="utf-8")
            with mock.patch.dict(os.environ, {"FORGE_ATTEMPT_DIR": root}), \
                    mock.patch.object(
                        patch, "prepare_and_lint",
                        side_effect=lambda value, _inventory, **_: (value, [])):
                with self.assertRaisesRegex(SystemExit, "gave up after 1 attempts"):
                    patch.generate(
                        "make the voice darker", inventory, None, retries=0,
                        response_file=str(response), base_patch=base)

    def test_saved_response_runs_identity_and_cartog_repairs_before_intent(self):
        def entry(params, inputs, outputs):
            return {
                "params": params,
                "inputs": inputs,
                "outputs": outputs,
                "inputs_xy": [(float(index), 0.0)
                              for index in range(len(inputs))],
                "outputs_xy": [(float(index), 1.0)
                               for index in range(len(outputs))],
            }

        vco = entry([{"id": 2, "name": "Frequency", "min": -54.0,
                      "max": 54.0}], ["1V/octave pitch"], ["Sawtooth"])
        vco["name"] = "VCO"
        delay = entry([
            {"id": 3, "name": "Mix", "min": 0.0, "max": 1.0},
            {"id": 7, "name": "Mix CV", "min": -1.0, "max": 1.0},
        ], ["Time", "Feedback", "Tone", "Mix", "Audio", "Clock"],
            ["Mix", "Wet"])
        delay["name"] = "Delay"
        audio = entry([], ["Left", "Right"], ["Left", "Right"])
        audio["name"] = "Audio 2"
        inventory = {
            "Fundamental": {"name": "Fundamental", "modules": {
                "VCO": vco, "Delay": delay}},
            "Alternate": {"name": "Alternate", "modules": {
                "VCO": json.loads(json.dumps(vco)),
                "Delay": json.loads(json.dumps(delay))}},
            "Core": {"name": "Core", "modules": {
                "AudioInterface2": audio}},
        }
        response_patch = {
            "version": "2.6.6",
            "modules": [
                {"id": 1, "plugin": "Core", "model": "VCO",
                 "params": [{"id": 2, "value": -12.0}]},
                {"id": 2, "plugin": "Core", "model": "Delay",
                 "params": [{"id": 3, "value": 0.5}]},
                {"id": 3, "plugin": "Core", "model": "AudioInterface2"},
            ],
            "cables": [{"id": 1, "outputModuleId": 1, "outputId": 0,
                        "inputModuleId": 2, "inputId": 7}],
        }
        with tempfile.TemporaryDirectory() as root:
            response = pathlib.Path(root) / "response.txt"
            response.write_text(self._response(response_patch), encoding="utf-8")
            with mock.patch.dict(os.environ, {"FORGE_ATTEMPT_DIR": root}), \
                    mock.patch.object(
                        patch, "prepare_and_lint",
                        side_effect=lambda value, _inventory, **_: (value, [])), \
                    mock.patch.object(patch, "configure_audio", return_value=None), \
                    mock.patch.object(
                        patch, "audibility",
                        return_value=(patch.AUDIBLE, "audible")):
                got, _, shortfall = patch.generate(
                    "use Fundamental/VCO and Fundamental/Delay",
                    inventory, None, retries=0, response_file=str(response))

        identities = {(module["plugin"], module["model"])
                      for module in got["modules"]}
        self.assertIn(("Fundamental", "VCO"), identities)
        self.assertIn(("Fundamental", "Delay"), identities)
        self.assertEqual(got["cables"][0]["inputId"], 3)
        self.assertIsNone(shortfall)


if __name__ == "__main__":
    unittest.main()
