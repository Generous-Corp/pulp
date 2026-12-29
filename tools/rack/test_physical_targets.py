#!/usr/bin/env python3
"""Physical book targets reach real Rack knob values through patch.py."""

from __future__ import annotations

import copy
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import patch as P  # noqa: E402
import param_units  # noqa: E402


# Measured from Fundamental/VCO. Rack stores pitch as semitones from C4 while
# displaying Hz, so 440 Hz must be written near +9 rather than as raw 440.
VCO_FREQUENCY = {
    "id": 0, "name": "Frequency",
    "min": -54.0, "max": 54.0, "default": 0.0,
    "minValue": -54.0, "maxValue": 54.0, "defaultValue": 0.0,
    "unit": " Hz", "displayBase": 1.059463,
    "displayMultiplier": 261.62561, "displayOffset": 0.0,
}


def check(ok: bool, claim: str, detail: str = "") -> int:
    if ok:
        print(f"  ok     {claim}")
        return 0
    print(f"  WRONG  {claim}" + (f": {detail}" if detail else ""))
    return 1


def inventory() -> dict:
    return {"Fundamental": {"name": "Fundamental", "version": "2.6.4",
            "modules": {"VCO": {"name": "VCO", "description": "",
                                    "tags": ["Oscillator"],
                                    "params": [copy.deepcopy(VCO_FREQUENCY)]}}}}


def test_real_differing_unit_is_written_as_a_knob_position() -> int:
    inv = inventory()
    patch = {"modules": [{"id": 1, "plugin": "Fundamental", "model": "VCO",
                           "params": [{"id": 0, "physical": 440.0,
                                       "unit": "Hz"}]}]}
    errs = P.place_physical_targets(patch, inv)
    target = patch["modules"][0]["params"][0]
    bad = check(not errs, "a measured 440 Hz target is accepted", str(errs))
    bad += check(set(target) == {"id", "value"},
                 "the transient physical fields never reach the Rack patch",
                 str(target))
    bad += check(math.isclose(target.get("value", -1000), 9.0,
                              rel_tol=0, abs_tol=2e-4),
                 "440 Hz lands at Fundamental/VCO's nine-semitone knob position",
                 str(target))
    bad += check(not math.isclose(target.get("value", 0), 440.0),
                 "the physical number is not copied into the raw value")
    return bad


def test_refusals_are_atomic() -> int:
    inv = inventory()
    raw = {"modules": [{"id": 1, "plugin": "Fundamental", "model": "VCO",
                          "params": [{"id": 0, "value": 2.9}]}]}
    raw_before = copy.deepcopy(raw)
    raw_errs = P.place_physical_targets(raw, inv)
    bad = check(not raw_errs and raw == raw_before,
                "ordinary raw Rack targets remain untouched", str(raw_errs))

    patch = {"modules": [{"id": 1, "plugin": "Fundamental", "model": "VCO",
                           "params": [
                               {"id": 0, "physical": 440.0, "unit": "Hz"},
                               {"id": 0, "physical": 440.0, "unit": "ms"},
                           ]}]}
    before = copy.deepcopy(patch)
    errs = P.place_physical_targets(patch, inv)
    bad += check(any("not ms" in e for e in errs),
                 "a target in the wrong unit is refused", str(errs))
    bad += check(patch == before,
                 "one refused target prevents every partial conversion")

    duplicate = {"modules": [{"id": 1, "plugin": "Fundamental",
                                "model": "VCO", "params": [
        {"id": 0, "physical": 440.0, "unit": "Hz"},
        {"id": 0, "value": 9.0},
    ]}]}
    before = copy.deepcopy(duplicate)
    errs = P.place_physical_targets(duplicate, inv)
    bad += check(any("repeats param 0" in e for e in errs),
                 "a second row cannot override a placed physical target",
                 str(errs))
    bad += check(duplicate == before,
                 "duplicate control IDs preserve atomic refusal")

    unreachable = {"modules": [{"id": 1, "plugin": "Fundamental",
                                 "model": "VCO", "params": [
                                     {"id": 0, "physical": 1e30,
                                      "unit": "Hz"}]}]}
    errs = P.place_physical_targets(unreachable, inv)
    bad += check(any("cannot reach" in e for e in errs),
                 "an out-of-range physical target is refused, not clamped",
                 str(errs))
    return bad


def test_cello_rate_uses_our_manifest_shape_and_round_trips() -> int:
    inv = {"ForgeModular": {"name": "Forge Modular", "version": "0.0.0",
                            "modules": {"LFO": {"name": "LFO",
                                                "description": "",
                                                "tags": []}}}}
    P._add_port_names(inv)
    rate = inv["ForgeModular"]["modules"]["LFO"]["params"][0]
    patch = {"modules": [{"id": 1, "plugin": "ForgeModular", "model": "LFO",
                           "params": [{"id": 0, "physical": 7.5,
                                       "unit": "Hz"}]}]}
    errs = P.place_physical_targets(patch, inv)
    raw = patch["modules"][0]["params"][0].get("value")
    shown = param_units.to_display(raw, rate) if raw is not None else None
    bad = check(not errs, "the cello's 7.5 Hz rate is accepted", str(errs))
    bad += check(math.isclose(raw if raw is not None else -1000,
                              1.906890596, rel_tol=0, abs_tol=1e-7),
                 "7.5 Hz becomes Forge LFO's ~1.9069 raw knob value", str(raw))
    bad += check(math.isclose(shown if shown is not None else -1000,
                              7.5, rel_tol=0, abs_tol=1e-7),
                 "the written knob value converts forward to 7.5 Hz", str(shown))
    bad += check(not math.isclose(param_units.to_display(2.9, rate) or 0,
                                  7.5, rel_tol=0, abs_tol=0.01),
                 "the prior raw 2.9 value is explicitly not the 7.5 Hz target")
    return bad


def test_inventory_tells_the_model_the_physical_form() -> int:
    text = P.render_inventory(inventory())
    bad = check("physical" in text and "Hz" in text,
                "measured physical units reach the model inventory", text)
    contract = open(P.CONTRACT).read()
    bad += check('"physical": 40' in contract and '"unit": "Hz"' in contract,
                 "the model contract names the physical target shape")
    bad += check("Never invent a `physical` or `unit` field" in contract,
                 "the model contract forbids invented physical units")
    return bad


def test_physical_and_structural_errors_arrive_in_one_retry() -> int:
    inv = inventory()
    patch = {"modules": [
        {"id": 1, "plugin": "Fundamental", "model": "VCO", "pos": [0, 0],
         "params": [{"id": 0, "physical": 440.0, "unit": "ms"}]},
        {"id": 2, "plugin": "Missing", "model": "Nope", "pos": [10, 0]},
    ], "cables": []}
    _, errs = P.prepare_and_lint(patch, inv)
    bad = check(any("not ms" in error for error in errs),
                "the retry receives the physical-unit fault", str(errs))
    bad += check(any("not installed" in error for error in errs),
                 "the same retry also receives the independent lint fault",
                 str(errs))
    return bad


def test_missing_plugin_diagnostics_keep_every_model_pair() -> int:
    """A retry must see each invalid Rack identity, not just its owner.

    A model response commonly repeats one invented plugin with several model
    slugs.  Reporting only ``plugin is not installed`` lets a retry fix the
    owner while retaining every invalid model.  The pair-level diagnostics are
    the smallest useful correction and remain independent of Rack execution.
    """
    inv = inventory()
    patch = {"modules": [
        {"id": 1, "plugin": "VCV", "model": "VCO-1", "pos": [0, 0]},
        {"id": 2, "plugin": "VCV", "model": "VCF-1", "pos": [10, 0]},
        {"id": 3, "plugin": "VCV", "model": "LFO-1", "pos": [20, 0]},
    ], "cables": []}
    _, errors = P.prepare_and_lint(patch, inv)
    text = "\n".join(errors)
    bad = 0
    for pair in ("VCV/VCO-1", "VCV/VCF-1", "VCV/LFO-1"):
        bad += check(pair in text,
                     f"retry diagnostics name invalid identity {pair}", text)
    bad += check(text.count("is unavailable") == 3,
                 "one diagnostic is retained for each invalid pair", text)
    missing = {"modules": [
        {"plugin": "VCV", "model": "LFO-1"},
        {"plugin": "VCV", "model": "LFO-1"},
        {"plugin": "Fundamental", "model": "VCF-1"},
    ]}
    installed = {
        "Other": {"modules": {"LFO": {}}},
        "Fundamental": {"modules": {"LFO": {}, "VCF": {}}},
    }
    advice = P.module_retry_hints(missing, installed, installed, set(installed), None, set())
    bad += check(len(advice) == 2 and "Other/LFO" in advice[0]
                 and "Fundamental/LFO" in advice[0]
                 and advice[1].endswith("installed alternatives: Fundamental/VCF")
                 and "VCV/LFO" not in advice[0].split("installed alternatives: ")[-1]
                 and missing["modules"][0]["model"] == "LFO-1",
                 "ambiguous slugs produce bounded installed hints, never an alias rewrite",
                 repr(advice))
    allowed = {("Fundamental", "LFO"), ("Other", "LFO")}
    scoped = P.module_retry_hints(missing, installed, installed,
                                {"Fundamental"}, allowed, set())
    bad += check(len(scoped) == 1 and scoped[0].endswith("installed alternatives: Fundamental/LFO")
                 and not any("Other" in line for line in scoped),
                 "a retry may only point to makers and pairs in the plan", repr(scoped))
    bad += check(not P.module_retry_hints(missing, installed, {"Other": installed["Other"]},
                                        {"Fundamental"}, allowed, set())
                 and not P.module_retry_hints(missing, installed, installed,
                                              {"Fundamental"}, allowed, {("Fundamental", "LFO")}),
                 "a hidden or explicitly excluded alternative is not suggested")
    bad += check(not any("alternatives:" in line or "has:" in line
                         for line in P.module_identity_errors(missing, installed)),
                 "structural errors cannot leak suggestions from the unrestricted library")
    return bad


def test_unknown_model_fails_before_measurement_lookup() -> int:
    inv = inventory()
    patch = {"modules": [{"id": 1, "plugin": "Fundamental",
                           "model": "Oscillator", "pos": [0, 0],
                           "params": [{"id": 0, "physical": 440.0,
                                       "unit": "Hz"}]}], "cables": []}
    before = copy.deepcopy(patch)
    _, errs = P.prepare_and_lint(patch, inv)
    bad = check(any("has no model 'Oscillator'" in error for error in errs),
                "an unknown model is rejected by its exact identity", str(errs))
    bad += check(not any("measured parameter" in error for error in errs),
                 "an unknown model never asks for a Cartog measurement",
                 str(errs))
    bad += check(patch == before,
                 "identity refusal leaves every physical target untouched")

    known = {"modules": [{"id": 1, "plugin": "Fundamental",
                            "model": "VCO", "pos": [0, 0],
                            "params": [{"id": 99, "physical": 440.0,
                                        "unit": "Hz"}]}], "cables": []}
    _, control_errs = P.prepare_and_lint(known, inv)
    bad += check(any("no measured param 99" in error
                     for error in control_errs),
                 "the same measurement lookup reaches a known model",
                 str(control_errs))
    return bad


def test_rounded_measured_endpoint_is_accepted_without_broad_clamping() -> int:
    spec = {"id": 0, "name": "Cutoff frequency", "minValue": 0.006558,
            "maxValue": 0.993442, "unit": " Hz", "displayBase": 1024.0,
            "displayMultiplier": 8.1758}
    inv = {"Fundamental": {"modules": {"VCF": {"params": [spec]}}}}
    patch = {"modules": [{"id": 1, "plugin": "Fundamental", "model": "VCF",
                           "params": [{"id": 0, "physical": 8000, "unit": "Hz"}]}]}
    out_of_range = copy.deepcopy(patch)
    out_of_range["modules"][0]["params"][0]["physical"] = 8001
    before = copy.deepcopy(out_of_range)
    errors = P.place_physical_targets(patch, inv)
    bad = check(not errors and patch["modules"][0]["params"] ==
                [{"id": 0, "value": spec["maxValue"]}],
                "measured cutoff endpoint recovers the 8000 Hz request", str(errors))
    errors = P.place_physical_targets(out_of_range, inv)
    bad += check(any("cannot reach" in error for error in errors) and out_of_range == before,
                 "a genuinely out-of-range cutoff still fails atomically", str(errors))
    bad += check(param_units.place(spec, 8000, "Hz").clamped,
                 "strict direct placement retains its existing semantics")
    return bad


def main() -> int:
    bad = 0
    for fn in (test_real_differing_unit_is_written_as_a_knob_position,
               test_refusals_are_atomic,
               test_cello_rate_uses_our_manifest_shape_and_round_trips,
               test_inventory_tells_the_model_the_physical_form,
               test_physical_and_structural_errors_arrive_in_one_retry,
               test_missing_plugin_diagnostics_keep_every_model_pair,
               test_unknown_model_fails_before_measurement_lookup,
               test_rounded_measured_endpoint_is_accepted_without_broad_clamping):
        print(f"{fn.__name__}:")
        bad += fn()
    print("\n" + ("all good" if bad == 0 else f"FAILED ({bad})"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
