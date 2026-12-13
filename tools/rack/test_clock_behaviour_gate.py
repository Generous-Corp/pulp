#!/usr/bin/env python3
"""Real-Rack negative controls for the prompt-derived clock contract."""

from __future__ import annotations

import os
import pathlib
import subprocess
import tempfile
import unittest

HERE = pathlib.Path(__file__).resolve().parent
SDK = pathlib.Path.home() / "Library/Application Support/Forge Modular/sdk/Rack-SDK"

FIXTURE = r'''
#include <rack.hpp>
#include <algorithm>
#include <cmath>

struct ClockFixture final : rack::engine::Module {
    enum { RATE, WIDTH, PARAMS };
    enum { RATE_CV, RESET, SYNC, INPUTS };
    enum { CLOCK, PHASE, OUTPUTS };
    double phase = 0.0;
    bool reset_high = false;
    bool sync_high = false;

    ClockFixture() {
        config(PARAMS, INPUTS, OUTPUTS, 0);
        configParam(RATE, -3.f, 3.f, 0.f, "Rate");
        configParam(WIDTH, .05f, .95f, .5f, "Width");
        configInput(RATE_CV, "Rate CV");
        configInput(RESET, "Reset");
        configInput(SYNC, "Clock sync");
        configOutput(CLOCK, "Clock");
        configOutput(PHASE, "Phase");
    }

    void process(const ProcessArgs& args) override {
        const bool high = inputs[RESET].getVoltage() >= 2.f;
#ifndef IGNORE_RESET
        if (high && !reset_high) phase = 0.0;
#endif
        reset_high = high;
        const bool sync = inputs[SYNC].getVoltage() >= 2.f;
        if (sync && !sync_high) phase = 0.0;
        sync_high = sync;
#ifndef IGNORE_RATE
        float rate = params[RATE].getValue();
#else
        float rate = 0.f;
#endif
#ifndef IGNORE_RATE_CV
        rate += inputs[RATE_CV].getVoltage();
#endif
        const double hz = std::exp2(rate);
        phase += hz * args.sampleTime;
        phase -= std::floor(phase);
#ifndef IGNORE_WIDTH
        const float width = params[WIDTH].getValue();
#else
        const float width = .5f;
#endif
        outputs[CLOCK].setVoltage(phase < width ? 10.f : 0.f);
#ifndef FREEZE_PHASE
        outputs[PHASE].setVoltage(float(phase * 10.0));
#else
        outputs[PHASE].setVoltage(0.f);
#endif
    }
};

rack::engine::Module* forge_make_module() { return new ClockFixture; }
const char* forge_module_slug() { return "CLOCKFIXTURE"; }
bool forge_module_is_generator() { return true; }
const char* forge_input_role(int i) {
    return i == 0 ? "Pitch" : (i == 1 ? "Trigger" : "Clock");
}
const char* forge_output_role(int i) { return i == 0 ? "Clock" : "Cv"; }
const char* forge_output_name(int i) { return i == 0 ? "Clock" : "Phase"; }
bool forge_require_clock_contract() { return true; }
int forge_clock_output() { return 0; }
int forge_phase_output() { return 1; }
int forge_rate_param() { return 0; }
int forge_width_param() { return 1; }
int forge_reset_input() { return 1; }
'''

NORMALLED_CLOCK_FIXTURE = r'''
#include <rack.hpp>
#include <cmath>

struct NormalledClockFixture final : rack::engine::Module {
    enum { RATE, PARAMS };
    enum { CLOCK_INPUT, INPUTS };
    enum { HELD, OUTPUTS };
    double phase = 0.0;
    float held = 0.f;

    NormalledClockFixture() {
        config(PARAMS, INPUTS, OUTPUTS, 0);
        configParam(RATE, -2.f, 4.f, 0.f, "Internal clock rate");
        configInput(CLOCK_INPUT, "Clock");
        configOutput(HELD, "Held noise");
    }

    void process(const ProcessArgs& args) override {
        const double previous = phase;
        phase += std::exp2(params[RATE].getValue()) * args.sampleTime;
        phase -= std::floor(phase);
        const bool internal_edge = phase < previous;
        const bool external_edge = inputs[CLOCK_INPUT].isConnected() &&
            inputs[CLOCK_INPUT].getVoltage() >= 5.f;
        if (inputs[CLOCK_INPUT].isConnected() ? external_edge : internal_edge)
            held = float((args.frame % 17) - 8) * 0.4f;
        outputs[HELD].setVoltage(held);
    }
};

rack::engine::Module* forge_make_module() { return new NormalledClockFixture; }
const char* forge_module_slug() { return "NORMALLEDCLOCK"; }
bool forge_module_is_generator() { return true; }
const char* forge_input_role(int) { return "Clock"; }
const char* forge_output_role(int) { return "Cv"; }
const char* forge_output_name(int) { return "Held"; }
bool forge_require_clock_contract() { return false; }
int forge_clock_output() { return -1; }
int forge_phase_output() { return -1; }
int forge_rate_param() { return -1; }
int forge_width_param() { return -1; }
int forge_reset_input() { return -1; }
'''

DIVIDER_RESET_FIXTURE = r'''
#include <rack.hpp>

struct DividerResetFixture final : rack::engine::Module {
    enum { CLOCK_INPUT, RESET_INPUT, INPUTS };
    enum { DIV2_OUTPUT, DIV4_OUTPUT, DIV8_OUTPUT, OUTPUTS };
    bool clock_high = false;
    bool reset_high = false;
    unsigned count = 0;

    DividerResetFixture() { config(0, INPUTS, OUTPUTS, 0); }

    void process(const ProcessArgs&) override {
        const bool reset = inputs[RESET_INPUT].getVoltage() >= 2.f;
        const bool clock = inputs[CLOCK_INPUT].getVoltage() >= 2.f;
        if (reset && !reset_high)
            count = 0;
        else if (clock && !clock_high)
            ++count;
        reset_high = reset;
        clock_high = clock;
        outputs[DIV2_OUTPUT].setVoltage((count % 2) == 0 ? 10.f : 0.f);
        outputs[DIV4_OUTPUT].setVoltage((count % 4) == 0 ? 10.f : 0.f);
        outputs[DIV8_OUTPUT].setVoltage((count % 8) == 0 ? 10.f : 0.f);
    }
};

rack::engine::Module* forge_make_module() { return new DividerResetFixture; }
const char* forge_module_slug() { return "DIVIDERRESET"; }
bool forge_module_is_generator() { return true; }
const char* forge_input_role(int i) { return i == 0 ? "Clock" : "Trigger"; }
const char* forge_output_role(int) { return "Gate"; }
const char* forge_output_name(int) { return "Divided clock"; }
bool forge_require_clock_contract() { return false; }
int forge_clock_output() { return -1; }
int forge_phase_output() { return -1; }
int forge_rate_param() { return -1; }
int forge_width_param() { return -1; }
int forge_reset_input() { return -1; }
'''

BASELINE_INTERMEDIATE_GATE_FIXTURE = r'''
#include <rack.hpp>

// Emits an intermediate 5 V on the sine baseline stimulus but exact 0/10 V
// for the held +/-5 V transition stimulus. Every probe must satisfy the
// declared Gate contract, not just one of them.
struct IntermediateGate final : rack::engine::Module {
    enum { AUDIO_INPUT, INPUTS };
    enum { GATE_OUTPUT, OUTPUTS };
    IntermediateGate() { config(0, INPUTS, OUTPUTS, 0); }
    void process(const ProcessArgs&) override {
        const float v = inputs[AUDIO_INPUT].getVoltage();
        outputs[GATE_OUTPUT].setVoltage(v >= 4.99f ? 10.f : (v <= -4.99f ? 0.f : 5.f));
    }
};

rack::engine::Module* forge_make_module() { return new IntermediateGate; }
const char* forge_module_slug() { return "INTERMEDIATEGATE"; }
bool forge_module_is_generator() { return false; }
const char* forge_input_role(int) { return "Audio"; }
const char* forge_output_role(int) { return "Gate"; }
const char* forge_output_name(int) { return "Gate"; }
bool forge_require_clock_contract() { return false; }
int forge_clock_output() { return -1; }
int forge_phase_output() { return -1; }
int forge_rate_param() { return -1; }
int forge_width_param() { return -1; }
int forge_reset_input() { return -1; }
'''

CV_PHASE_FIXTURE = r"""
#include <rack.hpp>

// Input 0 only matters unless input 2 is its inverse: out = in0 * (in0 + in2).
// If the stimulus gives inputs 0 and 2 opposite phase (the per-input offset
// is half a CV period apart), input 0 is indistinguishable from muted and
// the gate falsely reports it inert.
struct CvPhaseFixture final : rack::engine::Module {
    enum { CV0, CV1, CV2, INPUTS };
    enum { OUT, OUTPUTS };
    CvPhaseFixture() { config(0, INPUTS, OUTPUTS, 0); }
    void process(const ProcessArgs&) override {
        const float a = inputs[CV0].getVoltage();
        const float c = inputs[CV2].getVoltage();
        outputs[OUT].setVoltage(a * (a + c) + 0.5f * inputs[CV1].getVoltage());
    }
};

rack::engine::Module* forge_make_module() { return new CvPhaseFixture; }
const char* forge_module_slug() { return "CVPHASE"; }
bool forge_module_is_generator() { return false; }
const char* forge_input_role(int) { return "Cv"; }
const char* forge_output_role(int) { return "Cv"; }
const char* forge_output_name(int) { return "Out"; }
bool forge_require_clock_contract() { return false; }
int forge_clock_output() { return -1; }
int forge_phase_output() { return -1; }
int forge_rate_param() { return -1; }
int forge_width_param() { return -1; }
int forge_reset_input() { return -1; }
"""

STATEFUL_GATE_FIXTURE = r"""
#include <rack.hpp>

// A valid 0/10 V gate for the first 60000 samples this instance ever
// processes, then a stuck 5 V. A transition probe that reuses the baseline
// module (instead of constructing a fresh one) sees the stuck state.
struct StatefulGate final : rack::engine::Module {
    enum { AUDIO_INPUT, INPUTS };
    enum { GATE_OUTPUT, OUTPUTS };
    unsigned long processed = 0;
    StatefulGate() { config(0, INPUTS, OUTPUTS, 0); }
    void process(const ProcessArgs&) override {
        const bool alive = processed++ < 60000;
        const float v = inputs[AUDIO_INPUT].getVoltage();
        outputs[GATE_OUTPUT].setVoltage(!alive ? 5.f : (v >= 0.f ? 10.f : 0.f));
    }
};

rack::engine::Module* forge_make_module() { return new StatefulGate; }
const char* forge_module_slug() { return "STATEFULGATE"; }
bool forge_module_is_generator() { return false; }
const char* forge_input_role(int) { return "Audio"; }
const char* forge_output_role(int) { return "Gate"; }
const char* forge_output_name(int) { return "Gate"; }
bool forge_require_clock_contract() { return false; }
int forge_clock_output() { return -1; }
int forge_phase_output() { return -1; }
int forge_rate_param() { return -1; }
int forge_width_param() { return -1; }
int forge_reset_input() { return -1; }
"""

TRANSITION_PHASE_FIXTURE = r"""
#include <rack.hpp>

// A Phase output that is a valid moving 0..10 V signal for the moving sine
// baseline, but jumps to 15 V (inside the broad +/-20 V range) once the input
// holds a stable plateau, as the transition stimulus does.
struct TransitionPhase final : rack::engine::Module {
    enum { AUDIO_INPUT, INPUTS };
    enum { PHASE_OUTPUT, OUTPUTS };
    float previous = 1e9f;
    TransitionPhase() { config(0, INPUTS, OUTPUTS, 0); }
    void process(const ProcessArgs&) override {
        const float v = inputs[AUDIO_INPUT].getVoltage();
        const bool plateau = v == previous;
        previous = v;
        outputs[PHASE_OUTPUT].setVoltage(plateau ? 15.f : 5.f + 0.9f * v);
    }
};

rack::engine::Module* forge_make_module() { return new TransitionPhase; }
const char* forge_module_slug() { return "TRANSITIONPHASE"; }
bool forge_module_is_generator() { return false; }
const char* forge_input_role(int) { return "Audio"; }
const char* forge_output_role(int) { return "Cv"; }
const char* forge_output_name(int) { return "Phase"; }
bool forge_require_clock_contract() { return false; }
int forge_clock_output() { return -1; }
int forge_phase_output() { return -1; }
int forge_rate_param() { return -1; }
int forge_width_param() { return -1; }
int forge_reset_input() { return -1; }
"""


TRANSITION_RANGE_FIXTURE = r"""
#include <rack.hpp>

// In range for the sine baseline, 30 V on a held plateau (transition probe).
struct TransitionRange final : rack::engine::Module {
    enum { AUDIO_INPUT, INPUTS };
    enum { OUT, OUTPUTS };
    float previous = 1e9f;
    TransitionRange() { config(0, INPUTS, OUTPUTS, 0); }
    void process(const ProcessArgs&) override {
        const float v = inputs[AUDIO_INPUT].getVoltage();
        const bool plateau = v == previous;
        previous = v;
        outputs[OUT].setVoltage(plateau ? 30.f : v);
    }
};

rack::engine::Module* forge_make_module() { return new TransitionRange; }
const char* forge_module_slug() { return "TRANSITIONRANGE"; }
bool forge_module_is_generator() { return false; }
const char* forge_input_role(int) { return "Audio"; }
const char* forge_output_role(int) { return "Audio"; }
const char* forge_output_name(int) { return "Out"; }
bool forge_require_clock_contract() { return false; }
int forge_clock_output() { return -1; }
int forge_phase_output() { return -1; }
int forge_rate_param() { return -1; }
int forge_width_param() { return -1; }
int forge_reset_input() { return -1; }
"""

class ClockBehaviourGate(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        if not (SDK / "libRack.dylib").is_file():
            raise unittest.SkipTest(f"Rack SDK unavailable at {SDK}")

    def run_fixture(self, define: str | None = None,
                    fixture_source: str = FIXTURE) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory() as root:
            root = pathlib.Path(root)
            fixture = root / "fixture.cpp"
            fixture.write_text(fixture_source)
            executable = root / "gate"
            command = [
                "clang++", "-std=c++20", "-O1", "-o", str(executable),
                str(HERE / "behaviour_gate.cpp"), str(fixture),
                f"-I{SDK / 'include'}", f"-I{SDK / 'dep/include'}",
                str(SDK / "libRack.dylib"),
            ]
            if define:
                command.append(f"-D{define}")
            built = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(0, built.returncode, built.stderr)
            return subprocess.run(
                [str(executable)], capture_output=True, text=True, timeout=30,
                env=dict(os.environ, DYLD_LIBRARY_PATH=str(SDK)))

    def test_gate_must_obey_contract_on_every_probe(self) -> None:
        result = self.run_fixture(fixture_source=BASELINE_INTERMEDIATE_GATE_FIXTURE)
        self.assertNotEqual(0, result.returncode, result.stdout + result.stderr)
        self.assertIn("did not produce repeated low/high events", result.stdout + result.stderr)

    def test_cv_inputs_keep_distinct_phases(self) -> None:
        result = self.run_fixture(fixture_source=CV_PHASE_FIXTURE)
        self.assertEqual(0, result.returncode, result.stdout + result.stderr)
        self.assertIn("input 0 affects the output", result.stdout)
        self.assertIn("input 2 affects the output", result.stdout)
        self.assertNotIn("input 0 changes no output", result.stdout)

    def test_transition_probe_uses_a_fresh_module(self) -> None:
        result = self.run_fixture(fixture_source=STATEFUL_GATE_FIXTURE)
        self.assertEqual(0, result.returncode, result.stdout + result.stderr)

    def test_phase_contract_applies_to_the_transition_probe(self) -> None:
        result = self.run_fixture(fixture_source=TRANSITION_PHASE_FIXTURE)
        self.assertNotEqual(0, result.returncode, result.stdout + result.stderr)
        self.assertIn("named Phase must move", result.stdout)

    def test_range_failure_reports_the_transition_trace(self) -> None:
        result = self.run_fixture(fixture_source=TRANSITION_RANGE_FIXTURE)
        self.assertNotEqual(0, result.returncode, result.stdout + result.stderr)
        self.assertIn("V transition)", result.stdout)
        self.assertIn("30.0", result.stdout)

    def test_complete_clock_passes(self) -> None:
        result = self.run_fixture()
        self.assertEqual(0, result.returncode, result.stdout + result.stderr)

    def test_frozen_width_fails(self) -> None:
        result = self.run_fixture("IGNORE_WIDTH")
        self.assertNotEqual(0, result.returncode)
        self.assertIn("WIDTH must materially increase", result.stdout)

    def test_ignored_reset_fails(self) -> None:
        result = self.run_fixture("IGNORE_RESET")
        self.assertNotEqual(0, result.returncode)
        self.assertIn("RESET must return PHASE", result.stdout)

    def test_frozen_phase_fails(self) -> None:
        result = self.run_fixture("FREEZE_PHASE")
        self.assertNotEqual(0, result.returncode)
        self.assertIn("requested PHASE must move", result.stdout)

    def test_non_monotonic_rate_fails(self) -> None:
        result = self.run_fixture("IGNORE_RATE")
        self.assertNotEqual(0, result.returncode)
        self.assertIn("RATE must monotonically increase", result.stdout)

    def test_ignored_rate_cv_fails(self) -> None:
        result = self.run_fixture("IGNORE_RATE_CV")
        self.assertNotEqual(0, result.returncode)
        self.assertIn("input 0 changes no output", result.stdout)

    def test_internal_rate_is_measured_with_normalled_clock_disconnected(self) -> None:
        result = self.run_fixture(fixture_source=NORMALLED_CLOCK_FIXTURE)
        self.assertEqual(0, result.returncode, result.stdout + result.stderr)
        self.assertIn("param 'Internal clock rate' affects the output", result.stdout)

    def test_divider_reset_is_not_hidden_by_clock_phase_alignment(self) -> None:
        result = self.run_fixture(fixture_source=DIVIDER_RESET_FIXTURE)
        self.assertEqual(0, result.returncode, result.stdout + result.stderr)
        self.assertIn("input 1 affects the output", result.stdout)


if __name__ == "__main__":
    unittest.main()
