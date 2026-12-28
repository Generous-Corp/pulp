#!/usr/bin/env python3
"""Zero-provider replay contract for generated Rack patches."""

from __future__ import annotations

import copy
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
        # A nonempty module and truthy invalid cables must fail before repair,
        # even if a later lint check would have emitted the same diagnostic.
        document = {"version": "2.6.6",
                    "modules": [{"id": 1, "plugin": "Core", "model": "VCO"}],
                    "cables": 1}
        with tempfile.TemporaryDirectory() as root:
            response = pathlib.Path(root) / "response.txt"
            response.write_text(self._response(document), encoding="utf-8")
            with mock.patch.dict(os.environ, {"FORGE_ATTEMPT_DIR": root}), \
                    mock.patch.object(patch, "repair_unique_installed_module_identities") as repair, \
                    mock.patch.object(patch, "audibility") as audio:
                with self.assertRaisesRegex(SystemExit, r"gave up after 1 attempts"):
                    patch.generate("a simple utility patch", {}, None,
                                   retries=0, response_file=str(response))
            repair.assert_not_called()
            audio.assert_not_called()
            evidence = "\n".join(path.read_text(encoding="utf-8")
                                   for path in pathlib.Path(root).glob("*.txt"))
            self.assertIn("patch cables must be a JSON array", evidence)

    def test_saved_response_discards_non_string_explanation_values(self):
        document = {"version": "2.6.6", "modules": [], "cables": []}
        response = self._response(document).replace(
            "{}", json.dumps({"purpose": 7, "other": {"nested": True}}))
        with tempfile.TemporaryDirectory() as root:
            path = pathlib.Path(root) / "response.txt"
            path.write_text(response, encoding="utf-8")
            with mock.patch.dict(os.environ, {"FORGE_ATTEMPT_DIR": root}), \
                    mock.patch.object(patch, "find_claude",
                                      side_effect=AssertionError("provider")), \
                    mock.patch.object(
                        patch, "prepare_and_lint",
                        side_effect=lambda value, _inventory, **_: (value, [])), \
                    mock.patch.object(patch, "configure_audio", return_value=None), \
                    mock.patch.object(
                        patch, "audibility", return_value=(patch.AUDIBLE, "audible")):
                got, why, shortfall = patch.generate(
                    "a simple utility patch", {}, None, retries=0,
                    response_file=str(path))
        self.assertEqual(got, document)
        self.assertEqual(why, {})
        self.assertIsNone(shortfall)

    def test_lint_rejects_cables_on_measured_empty_side_but_not_unknown(self):
        def inventory(destination):
            return {"A": {"modules": {
                "Source": {"outputs_xy": [(1.0, 1.0)]},
                "Destination": destination,
            }}}

        document = {"version": "2.6.6", "modules": [
            {"id": 1, "plugin": "A", "model": "Source", "pos": [0, 0]},
            {"id": 2, "plugin": "A", "model": "Destination", "pos": [100, 0]},
        ], "cables": [{"id": 1, "outputModuleId": 1, "outputId": 0,
                       "inputModuleId": 2, "inputId": 0}]}
        errors = patch.lint(document, inventory({"inputs_xy": []}))
        self.assertTrue(any("measured empty" in error for error in errors))
        unknown_errors = patch.lint(document, inventory({}))
        self.assertFalse(any("measured empty" in error for error in unknown_errors))

    def test_cartog_fold_distinguishes_empty_sides_and_knobs_from_unknown(self):
        import portmap_seed

        port = [{"index": 0, "name": "Audio", "x": 12, "y": 24}]
        for inputs, outputs in (([], port), (port, [])):
            for missing in (None, "inputs", "outputs", "params"):
                with self.subTest(inputs=inputs, missing=missing):
                    module = {}
                    inv = {"A": {"modules": {"Utility": module}}}
                    scan = {"plugin": "A", "model": "Utility", "inputs": inputs,
                            "outputs": outputs, "params": []}
                    if missing:
                        del scan[missing]
                    with mock.patch.object(portmap_seed, "entries", return_value=[scan]):
                        patch._add_portmap(inv)
                    self.assertEqual(patch.complete_authoring_surface(module),
                                     missing is None)
                    if missing:
                        self.assertNotIn(missing, module)
                    else:
                        self.assertEqual(module["params"], [])
                        empty = "outputs" if inputs else "inputs"
                        self.assertEqual(module[empty], [])
                        self.assertEqual(module[empty + "_xy"], [])

    def test_saved_response_runs_identity_and_cartog_repairs_before_intent(self):
        self._check_repaired_response({"4:0>2:7": "move the wet level"})

    def test_saved_response_accepts_scanned_source_without_inputs_or_knobs(self):
        self._check_repaired_response({"4:0>2:7": "move the wet level"}, scanned=True)

    def test_saved_response_keeps_notes_already_on_the_correct_jack(self):
        self._check_repaired_response({"4:0>2:3": "move the wet level"})
        self._check_repaired_response({"4:0>2:3": "move the wet level",
                                       "4:0>2:7": "stale knob ID"})

    def test_saved_response_repairs_ambiguous_owners_with_real_lint(self):
        self._check_repaired_response(
            {"4:0>2:7": "move the wet level"},
            vco_alternate_params=[{"id": 0, "name": "Tune", "min": -4.0,
                                   "max": 4.0}],
            alternate_delay_inputs=["Time", "Feedback", "Tone", "Mix"],
            response_vco_plugin="Core", response_delay_plugin="Alternate",
            prompt="make a simple oscillator with a modulated delay")

    def _check_repaired_response(self, notes, scanned=False,
                                 vco_alternate_params=None,
                                 alternate_delay_inputs=None,
                                 response_vco_plugin="Core",
                                 response_delay_plugin="Core",
                                 prompt=("use Fundamental/VCO and Fundamental/Delay "
                                         "and Fundamental/LFO")):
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
            {"id": 7, "name": "Mix CV", "min": -1.0, "max": 1.0, "default": 0},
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
        if vco_alternate_params is not None:
            inventory["Alternate"]["modules"]["VCO"]["params"] = \
                vco_alternate_params
        if alternate_delay_inputs is not None:
            inventory["Alternate"]["modules"]["Delay"]["inputs"] = \
                alternate_delay_inputs
            inventory["Alternate"]["modules"]["Delay"]["inputs_xy"] = [
                (float(index), 0.0)
                for index in range(len(alternate_delay_inputs))]

        lfo = {"name": "LFO", "roles_out": ["Cv"]}
        inventory["Fundamental"]["modules"]["LFO"] = lfo
        if scanned:
            import portmap_seed

            scan = {"plugin": "Fundamental", "model": "LFO", "inputs": [],
                    "outputs": [{"index": 0, "name": "Sine", "x": 3, "y": 5}],
                    "params": []}
            with mock.patch.object(portmap_seed, "entries", return_value=[scan]):
                patch._add_portmap(inventory)
        else:
            lfo["outputs"] = ["Sine"]
        patch._infer_port_roles(inventory)
        response_patch = {
            "version": "2.6.6",
            "modules": [
                {"id": 1, "plugin": response_vco_plugin, "model": "VCO",
                 "params": [{"id": 2, "value": -12.0}]},
                {"id": 2, "plugin": response_delay_plugin, "model": "Delay",
                 "params": [{"id": 3, "value": 0.5}]},
                {"id": 3, "plugin": "Core", "model": "AudioInterface2"},
                {"id": 4, "plugin": "Core" if scanned else "Fundamental", "model": "LFO"},
            ],
            "cables": [
                {"id": 1, "outputModuleId": 4, "outputId": 0,
                 "inputModuleId": 2, "inputId": 7},
                {"id": 2, "outputModuleId": 1, "outputId": 0,
                 "inputModuleId": 2, "inputId": 4},
                {"id": 3, "outputModuleId": 2, "outputId": 0,
                 "inputModuleId": 3, "inputId": 0}],
        }
        for index, module in enumerate(response_patch["modules"]):
            module["pos"] = [index * 24, 0]
        with tempfile.TemporaryDirectory() as root:
            response = pathlib.Path(root) / "response.txt"
            text = self._response(response_patch).replace("{}", json.dumps(notes))
            response.write_text(text, encoding="utf-8")
            with mock.patch.dict(os.environ, {"FORGE_ATTEMPT_DIR": root}), \
                    mock.patch.object(patch, "configure_audio", return_value=None), \
                    mock.patch.object(
                        patch, "audibility",
                        return_value=(patch.AUDIBLE, "audible")):
                got, why, shortfall = patch.generate(
                    prompt,
                    inventory, None, retries=0, response_file=str(response))

        identities = {(module["plugin"], module["model"])
                      for module in got["modules"]}
        self.assertIn(("Fundamental", "VCO"), identities)
        self.assertIn(("Fundamental", "Delay"), identities)
        self.assertIn(("Fundamental", "LFO"), identities)
        self.assertEqual(got["cables"][0]["inputId"], 3)
        self.assertIn({"id": 7, "value": 0.5}, got["modules"][1]["params"])
        self.assertEqual(why, {"4:0>2:3": "move the wet level"})
        self.assertIsNone(shortfall)

    def test_owners_are_filtered_before_resolving_unique_identity(self):
        tone = {"inputs": [], "outputs": ["Sine"], "params": []}
        inv = {p: {"modules": {"Tone": tone, "Other": {}}}
               for p in ("A", "B")}
        chosen = {"A": inv["A"], "B": {"modules": {"Other": {}}}}
        module = {"id": 1, "plugin": "Core", "model": "Tone"}

        def resolve(original=module, **rules):
            doc = {"modules": [original.copy()]}
            patch.repair_unique_installed_module_identities(doc, inv, **rules)
            return doc["modules"][0]["plugin"]

        self.assertEqual(resolve(), "Core")
        self.assertEqual(resolve(shown=chosen), "A")
        with mock.patch.dict(tone, outputs=None):
            self.assertEqual(resolve(shown=chosen), "Core")
        self.assertEqual(resolve(forbidden={("B", "Tone")}), "A")
        self.assertEqual(resolve(shown=chosen, forbidden={("A", "Tone")}), "Core")
        self.assertEqual(resolve(shown=chosen, allowed={("B", "Tone")}), "Core")
        self.assertEqual(resolve(shown=chosen, allowed=set()), "Core")
        self.assertEqual(resolve(dict(module, plugin="B"), shown=chosen), "B")
        self.assertEqual(resolve(dict(module, data={"state": 1}), shown=chosen), "Core")
        self.assertEqual(resolve(dict(module, version="2.1"), shown=chosen), "Core")
        self.assertEqual(resolve(shown=chosen, baseline={"modules": [
            dict(module, plugin="B")]}), "Core")
        with mock.patch.object(patch, "fresh_generation_refusal",
                               return_value="requires saved state"):
            self.assertEqual(resolve(shown=chosen), "Core")

    def test_cartog_repair_refuses_uncertain_or_occupied_jacks(self):
        doc = {"modules": [{"id": 1, "plugin": "A", "model": "LFO"},
                           {"id": 2, "plugin": "A", "model": "Delay"}],
               "cables": [{"id": 1, "outputModuleId": 1, "outputId": 0,
                           "inputModuleId": 2, "inputId": 7}]}
        knob = {"id": 7, "name": "Mix CV", "min": -1, "max": 1, "default": 0}
        info = {"inputs": ["Mix"], "inputs_xy": [[1, 2]], "roles_in": ["Cv"],
                "params": [knob]}
        modules = {"LFO": {"roles_out": ["Cv"]}, "Delay": info}
        inv = {"A": {"modules": modules}}
        valid = copy.deepcopy(doc)
        self.assertTrue(patch.repair_cartog_cv_inputs(valid, inv, {}))
        self.assertEqual(valid["cables"][0]["inputId"], 0)
        for override in ({"inputs_xy": []}, {"inputs_xy": [None]},
                         {"inputs_xy": [[]]}, {"inputs_xy": [[1, float("nan")]]},
                         {"roles_in": ["Audio"]}, {"roles_in": ["Pitch"]},
                         {"params": [dict(knob, min=0)]},
                         {"params": [knob, dict(knob, id=6)]},
                         {"inputs": ["Mix", "Mix"], "inputs_xy": [[1, 2], [2, 3]]},
                         {"inputs": ["Missing"]}, {"params": []},
                         {"inputs_xy": [[1, 2]] * 8}):
            with self.subTest(override=override), mock.patch.dict(info, override):
                self.assertFalse(patch.repair_cartog_cv_inputs(doc, inv, {}))
        with mock.patch.dict(modules["LFO"], roles_out=["Audio"]):
            self.assertFalse(patch.repair_cartog_cv_inputs(doc, inv, {}))
        doc["cables"].append(dict(doc["cables"][0], id=2, inputId=0))
        self.assertFalse(patch.repair_cartog_cv_inputs(doc, inv, {}))
        self.assertEqual(doc["cables"][0]["inputId"], 7)

    def test_mix_depth_uses_an_inferred_role_only_for_a_proven_pair(self):
        knob = {"id": 7, "name": "Mix CV", "min": -1, "max": 1, "default": 0}
        info = {"inputs": ["Mix", "Audio"], "params": [knob],
                "inputs_xy": [[1, 2], [2, 3]], "tags": ["Delay"]}
        for override, expected in (({}, "Cv"),
                                   ({"roles_in": ["Audio", "Audio"]}, "Audio"),
                                   ({"params": [None]}, "Audio"),
                                   ({"params": ["x", knob]}, "Audio"),
                                   ({"params": [knob, dict(knob, id=5)]}, "Audio"),
                                   ({"params": [dict(knob, min=0)]}, "Audio"),
                                   ({"inputs_xy": [None, [2, 3]]}, "Audio")):
            module = dict(info, **override)
            inv = {"A": {"modules": {"Delay": module}}}
            patch._infer_port_roles(inv)
            self.assertEqual(module["roles_in"], [expected, "Audio"])
            if expected == "Cv":
                authored = {"id": 7, "value": 0.0}
                doc = {"modules": [{"plugin": "A", "model": "Delay", "id": 2,
                                    "params": [authored.copy()]}],
                       "cables": [{"inputModuleId": 2, "inputId": 0}]}
                patch.cv_depth.open_depth_controls(doc, inv)
                self.assertEqual(doc["modules"][0]["params"], [authored])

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

    def test_saved_response_runs_mocked_lint_identity_and_cartog_repairs(self):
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
