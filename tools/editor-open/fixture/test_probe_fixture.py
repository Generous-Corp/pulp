#!/usr/bin/env python3
"""Run pulp-editor-ab-probe on the fixture plug-in and check what it reports.

Each case runs the probe on EditorAbFixture.clap in one fixture mode and asserts the field that
mode is built to move, so a probe that stops seeing the behaviour fails here. Every assertion is
two-sided: the well-behaved mode must read clean and the bad mode must read flagged.

  test_probe_fixture.py --probe <pulp-editor-ab-probe> --fixture <EditorAbFixture.clap or its executable>
                        [--windowed] [--case NAME ...]

Without --windowed only cases that open no window run (the probe is given --no-editor, or it
exits before loading the plug-in). --windowed runs the cases that open the editor in an
off-screen window instead.
"""

import argparse
import copy
import array
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

CASES = {}
MIDI_CASES = set()


def case(windowed=False, *, explicit=False):
    def reg(fn):
        CASES[fn.__name__] = (fn, windowed, explicit)
        return fn
    return reg


def midi_case(fn):
    MIDI_CASES.add(fn.__name__)
    return case()(fn)


class Ctx:
    def __init__(self, probe, fixture, tmp):
        self.probe = probe
        self.fixture = fixture
        self.tmp = Path(tmp)
        self.n = 0

    def run(self, mode, *args, editor=False, bundle=None, script=None, timeout=90, env_extra=None):
        """Run the probe in `mode`; returns (exit code, parsed JSON or None, stderr, run dir)."""
        self.n += 1
        d = self.tmp / f"run{self.n}-{mode}"
        d.mkdir()
        out, wav = d / "out.json", d / "out.wav"
        cmd = [self.probe, "--format", "clap", "--plugin", str(bundle or self.fixture),
               "--out", str(out), "--wav", str(wav), "--settle-ms", "200", *args]
        if not editor:
            cmd.append("--no-editor")
        if script is not None:
            sp = d / "editor.script"
            sp.write_text(script, encoding="utf-8")
            cmd += ["--script", str(sp)]
        env = dict(os.environ, EDITOR_AB_FIXTURE_MODE=mode, **(env_extra or {}))
        p = subprocess.run(cmd, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace",
                           timeout=timeout)
        data = load_observations(out) if out.exists() else None
        return p.returncode, data, p.stderr, d


def observation_problem(data):
    """Why a parsed probe JSON is not a usable observation record, or None. Every case reads its
    fields from this record, so a malformed, empty or truncated one must never reach them."""
    if not isinstance(data, dict):
        return f"not a JSON object ({type(data).__name__})"
    if data.get("schema_version") != 2:
        return f"schema_version {data.get('schema_version')!r}"
    for key, kind in (("plugin", str), ("attach_ok", bool), ("render_errors", int), ("block", int),
                      ("block_count", int),
                      ("rt_audio", dict), ("reopens", list)):
        if not isinstance(data.get(key), kind) or (kind is int and isinstance(data.get(key), bool)):
            return f"{key} missing or not {kind.__name__}: {data.get(key)!r}"
    steps = data.get("steps")
    if not isinstance(steps, list) or not steps:
        return "no steps"
    if any(not isinstance(s, dict) or not isinstance(s.get("name"), str) for s in steps):
        return "a step without a name"
    return None


def load_observations(path):
    """The probe's JSON as a dict, or {"_invalid": why} when it cannot be read as observations."""
    try:
        data = json.loads(Path(path).read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as e:
        return {"_invalid": f"unreadable JSON: {e}"}
    why = observation_problem(data)
    return {"_invalid": why} if why else data


def observed(failures, label, rc, d, err, want_rc=0):
    """The run's observations if it exited want_rc and wrote a valid record; otherwise None, with
    the reason recorded as a failure. Cases read fields only from what this returns."""
    if rc != want_rc:
        failures.append(f"{label}: exit {rc}, expected {want_rc}: {err.strip()[-300:]}")
        return None
    if d is None:
        failures.append(f"{label}: no observations written")
        return None
    if "_invalid" in d:
        failures.append(f"{label}: invalid observations: {d['_invalid']}")
        return None
    return d


def check(failures, cond, msg):
    if not cond:
        failures.append(msg)


@case()
def json_escapes_names_and_paths(ctx):
    """A plug-in name and bundle path holding a quote and a backslash come back intact."""
    f = []
    odd = ctx.tmp / 'odd "dir" \\ name'
    odd.mkdir()
    bundle = odd / "EditorAbFixture.clap"
    shutil.copytree(ctx.fixture, bundle, symlinks=True)
    rc, d, err, _ = ctx.run("good", bundle=bundle)
    d = observed(f, "good", rc, d, err)
    if not d:
        return f
    check(f, d.get("plugin") == 'Editor "AB" \\ Fixture', f"plugin {d.get('plugin')!r}")
    check(f, d.get("bundle") == str(bundle), f"bundle {d.get('bundle')!r}")
    check(f, str(bundle) in d.get("loaded_images", ""), "loaded_images lacks the bundle path")
    return f


BAD_SCRIPTS = [
    # (script, line the probe must name, words its message must contain)
    ("click 10 10\n", 1, "before the first label"),
    ("idle 5\nlive_resize 400 300 500 400 3 16\nlabel late\n", 2, "before the first label"),
    ("label a\nwatch 100\nidle 10\nwatch 100\n", 4, "second watch"),
    ("label a\nidle 5\nlabel a\n", 3, "already used"),
    ("label editor_open\n", 1, "already used"),
    ("label reopen_1\n", 1, "reserved"),
    ("label a\nfrobnicate 1\n", 2, "unknown op"),
    ("label a\nclick 10\n", 2, "takes 2 argument"),
    ("label a\ndrag 1 2 3 x 5 5\n", 2, "not a number"),
    ("# comment\n\nlabel a\nkey zz\n", 4, "not a key name"),
    ("label a\nkey a meta\n", 2, "modifier"),
    ("label a\nreopen 0 100\n", 2, "reopen needs"),
]


@case()
def script_errors_name_their_line(ctx):
    """An ambiguous or malformed script exits 2 naming its line, before anything is measured."""
    f = []
    for text, line, words in BAD_SCRIPTS:
        rc, d, err, _ = ctx.run("good", script=text, timeout=30)
        tag = text.strip().replace("\n", " | ")
        check(f, rc == 2, f"[{tag}] exit {rc}, expected 2")
        check(f, f"script line {line}:" in err and words in err,
              f"[{tag}] stderr {err.strip()!r} lacks 'script line {line}:' and {words!r}")
        check(f, d is None, f"[{tag}] wrote observations")
    run_dir = ctx.tmp / "missing-script"
    run_dir.mkdir()
    missing = run_dir / "missing.script"
    rc2 = subprocess.run([ctx.probe, "--format", "clap", "--plugin", str(ctx.fixture), "--no-editor",
                          "--script", str(missing), "--out", str(run_dir / "m.json")],
                         capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30)
    check(f, rc2.returncode == 2 and "cannot read" in rc2.stderr,
          f"unreadable script: exit {rc2.returncode}, stderr {rc2.stderr.strip()!r}")
    # The control: a well-formed script with labelled input and one watch per step is accepted.
    good = ("# input under labels\nlabel turn\nclick 10 10\ndrag 10 10 40 40 3 16\n"
            "label look\nwatch 200\nlabel grow\nlive_resize 400 300 480 360 2 16\n"
            "right_click 5 5\nkey a shift\ntext hi there\nreopen 1 100\n")
    rc, d, err, _ = ctx.run("good", script=good, timeout=60)
    observed(f, "valid script", rc, d, err)
    return f


@case()
def state_restore_must_restore(ctx):
    """state_ok holds only when a restore brings moved parameters back to the saved state."""
    f = []
    rc, d, err, _ = ctx.run("good")
    d = observed(f, "good", rc, d, err)
    if d:
        check(f, d.get("state_ok") is True, f"good: state_ok {d.get('state_ok')!r}, state {d.get('state')!r}")
        check(f, "moved=2/2" in d.get("state", ""), f"good: parameters not moved: {d.get('state')!r}")
    rc, d, err, _ = ctx.run("noop_restore")
    d = observed(f, "noop_restore", rc, d, err)
    if d:
        check(f, d.get("state_ok") is False, f"noop_restore: state_ok {d.get('state_ok')!r}")
        check(f, "params_differing=2" in d.get("state", "") and "mismatched" in d.get("state", ""),
              f"noop_restore: mismatch not named: {d.get('state')!r}")
    return f


def wav_peak(path):
    """Largest absolute sample in the probe's float32 stereo WAV, and the sample count."""
    data = Path(path).read_bytes()
    at = data.index(b"data") + 8
    samples = array.array("f")
    samples.frombytes(data[at:at + (len(data) - at) // 4 * 4])
    return max((abs(x) for x in samples), default=0.0), len(samples)


def wav_coverage_problem(d, path, lo=0.05, hi=0.5):
    """Why the WAV does not hold exactly the blocks that rendered, at a live level, or None.

    The record's block_count is every block the run processed, including those between steps (the
    steps' own audio_blocks leave those out). A failed one is in render_errors and is not written,
    so the WAV holds exactly (block_count - render_errors) stereo blocks, and its peak sits in
    [lo, hi): silent or empty audio fails the lower bound, the planted 0.9 level of a failed block
    the upper one."""
    try:
        peak, n = wav_peak(path)
    except (OSError, ValueError) as e:
        return f"WAV unreadable: {e}"
    block = d["block"]
    blocks = d["block_count"]
    want = blocks - d["render_errors"]
    got = n / (2 * block)
    if n == 0 or got != want:
        return f"WAV holds {got:g} blocks; {blocks} rendered minus {d['render_errors']} failed is {want}"
    if not lo <= peak < hi:
        return f"WAV peak {peak:.3f} outside [{lo}, {hi})"
    return None


@case()
def render_failures_are_counted_and_dropped(ctx):
    """A block the plug-in reports failed is counted and its output never reaches the WAV."""
    f = []
    rc, d, err, run = ctx.run("good")
    d = observed(f, "good", rc, d, err)
    if d:
        check(f, d["render_errors"] == 0, f"good: render_errors {d['render_errors']!r}")
        check(f, all(isinstance(s.get("block_cpu_ms_p99"), float) for s in d["steps"]),
              "good: a step lacks block_cpu_ms_p99")
        why = wav_coverage_problem(d, run / "out.wav")
        check(f, why is None, f"good: {why}")
    rc, d, err, run = ctx.run("render_fail")
    d = observed(f, "render_fail", rc, d, err)
    if d:
        total = d["render_errors"]
        check(f, total > 0, f"render_fail: render_errors {total!r}")
        per_step = sum(s.get("render_errors", 0) for s in d["steps"])
        check(f, 0 < per_step <= total, f"render_fail: steps count {per_step} of {total}")
        # Failed blocks are left out, the rest are there and live, and no 0.9 block got through.
        why = wav_coverage_problem(d, run / "out.wav")
        check(f, why is None, f"render_fail: {why}")
    return f


@case()
def setup_failures_exit_3(ctx):
    """A factory with no plug-in, or no factory at all, is a load failure with no observations."""
    f = []
    for mode, words in (("no_factory", "no CLAP plug-in factory"),
                        ("empty_factory", "lists no plug-in")):
        rc, d, err, _ = ctx.run(mode, timeout=30)
        check(f, rc == 3 and d is None and words in err,
              f"{mode}: exit {rc}, wrote JSON {d is not None}, stderr {err.strip()!r}")
    return f


def note_schedule(frames, block, port=0):
    return [[b * block + 5, port, "note-on" if b % 100 == 0 else "note-off",
             -1, 0, 60, 100.0 / 127.0 if b % 100 == 0 else 0.0]
            for b in range(0, frames // block, 50)]


def check_midi_timeline(f, d):
    """Assert known absolute offsets, block spacing and independent step ownership."""
    frames, block = d.get("midi_frames", 0), d["block"]
    events = d.get("midi_out", [])
    check(f, frames >= 100 * block and d.get("midi_complete") is True,
          f"incomplete MIDI observation: {frames} samples")
    check(f, events == note_schedule(frames, block),
          f"continuous note schedule differs: {events[:6]!r} ({len(events)} events)")
    previous_end = 0
    for step in d["steps"]:
        lo, hi = step.get("midi_begin_frame", -1), step.get("midi_end_frame", -1)
        check(f, 0 <= lo <= hi <= frames and lo % block == hi % block == 0,
              f"{step['name']}: invalid MIDI interval {lo}, {hi}")
        expected_blocks = 0 if step["name"] == "state" else step.get("audio_blocks")
        check(f, lo >= previous_end and (hi - lo) // block == expected_blocks,
              f"{step['name']}: overlapping bounds or wrong block count")
        previous_end = hi
        check(f, step.get("midi_out") == [e for e in events if lo <= e[0] < hi],
              f"{step['name']}: wrong MIDI step ownership")
    for name in ("audio_editor_closed", "idle_end"):
        check(f, any(step["name"] == name and step.get("midi_out") for step in d["steps"]),
              f"{name}: no notes assigned to a long processing interval")


@midi_case
def midi_only_plugins_report_their_buses_and_notes(ctx):
    f = []
    rc, d, err, run_dir = ctx.run("midi_only", "--block", "128")
    d = observed(f, "midi_only", rc, d, err)
    if d:
        check(f, d.get("bus_layout") == {"audio_in": 0, "audio_out": 0, "note_in": 1, "note_out": 1,
                                         "audio_inputs": [], "audio_outputs": []},
              f"midi_only bus_layout {d.get('bus_layout')!r}")
        check_midi_timeline(f, d)
        peak, n = wav_peak(run_dir / "out.wav")
        check(f, n > 0 and peak == 0, f"midi_only: output is not silence (peak {peak}, {n} samples)")
        sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
        import editor_ab
        rows = {row["gate"]: row["verdict"] for row in editor_ab.gates([d], [d])}
        for name in ("audio-unchanged", "audio-with-editor", "audio-level-spectrum"):
            check(f, rows.get(name) == "n/a", f"MIDI-only audio gate {name}: {rows.get(name)}")
    rc, d, err, _ = ctx.run("midi_no_ports", timeout=30)
    check(f, rc == 3 and d is None and "no audio output port and no note output port" in err,
          f"midi_no_ports: exit {rc}, wrote JSON {d is not None}, stderr {err.strip()[-200:]!r}")

    # These controls exercise both ways a MIDI plug-in can have no audio output. The first
    # omits the optional audio-ports extension entirely. The second keeps a negotiated mono
    # audio input, so setup must pass that layout through to the process callback.
    for mode, inputs in (("midi_echo_no_audio_ports", []), ("midi_mono_audio_echo", [1])):
        rc, d, err, _ = ctx.run(mode, "--block", "128")
        d = observed(f, mode, rc, d, err)
        if not d:
            continue
        layout = d.get("bus_layout", {})
        check(f, layout.get("audio_inputs") == inputs and layout.get("audio_outputs") == [] and
              layout.get("note_in") == 1 and layout.get("note_out") == 1,
              f"{mode}: negotiated layout {layout!r}")
        check_midi_timeline(f, d)
        check(f, d.get("midi_out") == note_schedule(d["midi_frames"], d["block"]),
              f"{mode}: input notes were not echoed")
    return f


def midi_judge(a, b, common_extent=False):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    import editor_ab
    if common_extent:
        a, b = copy.deepcopy(a), copy.deepcopy(b)
        frames = min(a["midi_frames"], b["midi_frames"])
        for r in (a, b):
            r["midi_frames"] = frames
            r["midi_out"] = [e for e in r["midi_out"] if e[0] < frames]
            for step in r["steps"]:
                lo = step["midi_begin_frame"] = min(step["midi_begin_frame"], frames)
                hi = step["midi_end_frame"] = min(step["midi_end_frame"], frames)
                step["midi_out"] = [e for e in r["midi_out"] if lo <= e[0] < hi]
    return editor_ab.midi_output_verdict([a], [b])[0]


@midi_case
def midi_input_drives_notes_in_each_supported_dialect(ctx):
    f, reference = [], None
    for mode, dialect in (("midi_echo", "clap"), ("midi_raw_echo", "midi1"),
                          ("midi_raw_pref_echo", "midi1"), ("midi_mpe_echo", "mpe"),
                          ("midi_ump_echo", "midi2"), ("midi_drop", "clap"), ("midi_changed", "clap")):
        rc, d, err, _ = ctx.run(mode, "--block", "128")
        d = observed(f, mode, rc, d, err)
        if not d:
            continue
        events, frames, block = d.get("midi_out", []), d.get("midi_frames", 0), d["block"]
        check(f, d.get("midi_input_dialects") == [dialect], f"{mode}: wrong input dialect receipt")
        expected = note_schedule(frames, block)
        if mode == "midi_echo":
            reference = d
            check_midi_timeline(f, d)
            check(f, midi_judge(d, d) == "pass", "echo control did not pass")
        elif dialect in ("midi1", "mpe"):
            channel = 1 if dialect == "mpe" else 0
            expected = [[e[0], 0, "midi", (0x90 if e[2] == "note-on" else 0x80) | channel, 60,
                         100 if e[2] == "note-on" else 0] for e in expected]
            check(f, bool(events) and events == expected, f"{mode}: wrong on/off responses: {events[:4]}")
            if mode == "midi_raw_pref_echo" and reference:
                check(f, reference["bus_layout"] == d["bus_layout"] and
                      midi_judge(reference, d, common_extent=True) == "INCONCLUSIVE",
                      "same-layout echoes with different preferences got a MIDI verdict")
        elif mode == "midi_ump_echo":
            expected = [[e[0], 0, "midi2", 0x40903c00 if e[2] == "note-on" else 0x40803c00,
                         0xc9920000 if e[2] == "note-on" else 0, 0, 0] for e in expected]
            check(f, bool(events) and events == expected, f"UMP input did not produce on/off responses: {events[:4]}")
        elif reference:
            check(f, midi_judge(reference, d, common_extent=True) == "FAIL", f"{mode}: bad response passed")
            if mode == "midi_drop":
                check(f, not events, "drop fixture emitted events")
            else:
                for e in expected:
                    e[5] = 61
                check(f, bool(events) and events == expected, "changed fixture did not transpose notes")
    return f


@midi_case
def midi_payloads_ports_and_failed_blocks_are_observed(ctx):
    f, port_control = [], None
    for mode in ("midi_sysex", "midi_sysex_burst", "midi_ump", "midi_unsupported", "midi_render_fail",
                 "midi_precise", "midi_port0", "midi_port1"):
        rc, d, err, _ = ctx.run(mode, "--block", "128")
        d = observed(f, mode, rc, d, err)
        if not d:
            continue
        events = d.get("midi_out", [])
        if mode in ("midi_unsupported", "midi_render_fail"):
            check(f, d.get("midi_complete") is False and midi_judge(d, d) == "INCONCLUSIVE",
                  f"{mode}: incomplete output was accepted")
        elif mode == "midi_sysex_burst":
            check(f, len(events) == 15 and all(len(e) == 32768 + 3 for e in events),
                  "SysEx capture did not charge the record as well as its payload")
            check(f, d.get("midi_complete") is False and midi_judge(d, d) == "INCONCLUSIVE",
                  "capture budget exhaustion was judged as complete output")
        elif mode == "midi_precise":
            expected = note_schedule(d.get("midi_frames", 0), d["block"])
            for event in expected:
                if event[2] == "note-on":
                    event[-1] = 1e-30
            check(f, bool(events) and events == expected, "native velocity lost precision")
            check(f, midi_judge(d, d) == "pass", "precise native payload did not pass")
        elif mode in ("midi_sysex", "midi_ump"):
            payload = ([0, "sysex", 0xf0, 0x7d, 1, 2, 3, 0xf7] if mode == "midi_sysex"
                       else [0, "midi2", 0x40903c00, 0xc9920000, 0, 0])
            check(f, bool(events) and all(e[1:] == payload for e in events),
                  f"{mode}: payload missing or truncated: {events[:4]}")
            check(f, midi_judge(d, d) == "pass", f"{mode}: complete payload did not pass")
        else:
            port = 0 if mode == "midi_port0" else 1
            check(f, d.get("bus_layout", {}).get("note_out") == 2 and
                  events == note_schedule(d.get("midi_frames", 0), d["block"], port) and bool(events),
                  f"{mode}: output port or timing was lost")
            if port == 0:
                port_control = d
                check(f, midi_judge(d, d) == "pass", "port control did not pass")
            elif port_control:
                check(f, midi_judge(port_control, d, common_extent=True) == "FAIL", "changed output port passed")
    return f


@midi_case
def midi_note_on_needs_a_channel_and_key_but_note_off_can_use_wildcards(ctx):
    f = []
    for mode in ("midi_wildcard_note_on", "midi_wildcard_note_off"):
        rc, d, err, _ = ctx.run(mode, "--block", "128")
        d = observed(f, mode, rc, d, err)
        if not d:
            continue
        expected = note_schedule(d["midi_frames"], d["block"])
        if mode == "midi_wildcard_note_on":
            expected = [e for e in expected if e[2] == "note-off"]
            complete = False
        else:
            for e in expected:
                if e[2] == "note-off":
                    e[4:6] = [-1, -1]
            complete = True
        check(f, d.get("midi_complete") is complete, f"{mode}: wrong capture completeness")
        check(f, bool(expected) and d.get("midi_out") == expected, f"{mode}: wrong captured notes")
    return f


@case(explicit=True)
def startup_overrun_is_counted_outside_steps(ctx):
    failures = []
    for mode, expected in (("midi_only", 0), ("midi_startup_overrun", 1)):
        rc, receipt, err, _ = ctx.run(mode, "--block", "128", "--rate", "48000")
        receipt = observed(failures, mode, rc, receipt, err)
        if not receipt:
            continue
        check_midi_timeline(failures, receipt)
        if expected:
            first_step = receipt["steps"][0]
            check(failures, first_step["name"] == "audio_editor_closed" and
                  first_step["midi_begin_frame"] >= receipt["block"],
                  f"{mode}: first render did not start before the first step")
        total = receipt.get("blocks_over_budget")
        waiting = receipt.get("blocks_over_budget_waiting")
        if type(total) is not int or type(waiting) is not int:
            failures.append(f"{mode}: missing integer run-wide overrun counts")
            continue
        step_total = sum(s["blocks_over_budget"] for s in receipt["steps"])
        step_waiting = sum(s["blocks_over_budget_waiting"] for s in receipt["steps"])
        outside_total, outside_waiting = total - step_total, waiting - step_waiting
        outside_computing = outside_total - outside_waiting
        check(failures, 0 <= outside_waiting <= outside_total,
              f"{mode}: inconsistent run-wide and per-step counts")
        check(failures, outside_computing == expected,
              f"{mode}: {outside_computing} computing overruns outside steps, expected {expected}")
    return failures


@case(windowed=True)
def midi_parameter_response_replays_at_the_reference_sample(ctx):
    f = []
    def run(idle, *extra, mode="midi_param_echo", param=1, value=0.25):
        script = f"label idle_before_param\nidle {idle}\nlabel param\nset_param {param} {value}\n"
        rc, d, err, _ = ctx.run(mode, "--block", "128", *extra, editor=True, script=script)
        d = observed(f, f"{mode}: set_param {param} {value} with {idle} ms delay", rc, d, err)
        if d:
            check(f, d.get("attach_ok") is True and
                  any(s.get("ops") == ["set_param"] for s in d["steps"] if s["name"] == "param"),
                  f"{mode}: scripted parameter action did not run")
        return d

    a = run(750)
    if not a:
        return f
    changes = a.get("midi_param_changes", [])
    check(f, a.get("midi_complete") is True and len(changes) == 1 and changes[0][1:] == [1, 0.25],
          f"reference did not record the applied parameter: {changes!r}")
    if not changes:
        return f
    same_default = run(0, value=0.5)
    if same_default:
        check(f, same_default.get("midi_complete") is True and
              len(same_default.get("midi_param_changes", [])) == 1 and
              same_default["midi_param_changes"][0][1:] == [1, 0.5],
              "same-default parameter initialization was not acknowledged")
    frame = changes[0][0]
    b = run(0, "--midi-param-frame", str(frame))
    if not b:
        return f
    start = lambda d: next(s["midi_begin_frame"] for s in d["steps"] if s["name"] == "param")
    check(f, start(a) - start(b) >= 50 * a["block"], "script action did not move across a note boundary")
    check(f, b.get("midi_complete") is True and b.get("midi_param_changes") == changes,
          "candidate changed the parameter at a different sample")
    for d in (a, b):
        block = d["block"]
        expected = note_schedule(d["midi_frames"], block)
        for e in expected:
            if e[0] - 5 >= frame:
                e[5] = 61
        check(f, expected and expected[0][5] == 60 and expected[-1][5] == 61 and d["midi_out"] == expected,
              "note response did not change at the scheduled sample")
    late = run(0, "--midi-param-frame", "0")
    if late:
        check(f, late.get("midi_complete") is False and late.get("midi_param_changes") == [],
              "a missed replay deadline silently changed the stimulus")
    # The explicit replay frame acknowledges a set to the default the same way the recorded one does.
    at_default = run(0, "--midi-param-frame", str(frame), value=0.5)
    if at_default:
        check(f, at_default.get("midi_complete") is True and
              at_default.get("midi_param_changes") == [[frame, 1, 0.5]],
              f"same-default set at the replay frame: {at_default.get('midi_param_changes')!r}")
        check(f, at_default["midi_out"] == note_schedule(at_default["midi_frames"], at_default["block"]),
              "a set to the default changed the note schedule")
    for mode, param, value in (("midi_param_undeclared", 3, 0.25),
                               ("midi_param_ignored", 1, 0.25)):
        d = run(0, "--midi-param-frame", str(frame), mode=mode, param=param, value=value)
        if d:
            check(f, d.get("midi_complete") is False and d.get("midi_param_changes") == [],
                  f"{mode}: an unverified parameter change received a sample receipt")
            check(f, d["midi_out"] == note_schedule(d["midi_frames"], d["block"]),
                  f"{mode}: replay changed the untransposed note schedule")
    return f


@midi_case
def audio_note_outputs_and_auxiliary_buses_keep_audio_gating(ctx):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    import editor_ab
    f, layouts = [], {}
    for mode in ("good", "audio_midi", "audio_aux_mono", "audio_aux_stereo"):
        rc, d, err, run_dir = ctx.run(mode, "--block", "128")
        d = observed(f, mode, rc, d, err)
        if not d:
            continue
        layout = d.get("bus_layout", {})
        layouts[mode] = layout
        expected_in = [2, 1] if mode == "audio_aux_mono" else [2, 2] if mode == "audio_aux_stereo" else [2]
        check(f, layout.get("audio_inputs") == expected_in and layout.get("audio_outputs") == [2],
              f"{mode}: incomplete audio bus layout {layout}")
        check(f, "midi_out" not in d and all("midi_out" not in step for step in d["steps"]),
              f"{mode}: audio plug-in has MIDI observations")
        check(f, "midi-output" not in {g["gate"] for g in editor_ab.gates([d], [d])},
              f"{mode}: audio plug-in acquired a functional MIDI gate")
        if mode == "audio_midi":
            peak, n = wav_peak(run_dir / "out.wav")
            check(f, layout.get("note_out") == 1 and n > 0 and peak > 0, "hybrid control lacks audio or note output")
    if len(layouts) == 4:
        check(f, layouts["audio_aux_mono"] != layouts["audio_aux_stereo"] != layouts["good"],
              "auxiliary-bus-only change or removal was invisible")
    return f


@case()
def rt_audio_reports_whether_it_applied(ctx):
    """rt_audio says whether the time-constraint policy was asked for and whether it took."""
    f = []
    rc, d, err, _ = ctx.run("good")
    d = observed(f, "without --rt-audio", rc, d, err)
    rt = d["rt_audio"] if d else {}
    check(f, not d or (rt.get("requested") is False and rt.get("applied") is False),
          f"without --rt-audio: {rt!r}")
    rc, d, err, _ = ctx.run("good", "--rt-audio")
    d = observed(f, "with --rt-audio", rc, d, err)
    if not d:
        return f
    rt = d["rt_audio"]
    check(f, rt.get("requested") is True and isinstance(rt.get("applied"), bool)
          and isinstance(rt.get("kr"), int), f"with --rt-audio: {rt!r}")
    check(f, not rt.get("applied") or rt.get("kr") == 0, f"applied with a failing kr: {rt!r}")
    print(f"     note: rt_audio here = {rt!r}")
    return f


def step(d, name):
    return next((s for s in (d or {}).get("steps", []) if s["name"] == name), None)


GOOD_SCRIPT = ("label turn\nclick 100 100\nlabel grow\nlive_resize 400 300 480 360 3 32\n"
               "label look\nwatch 300\nreopen 1 200\n")


@case()
def bad_observations_are_rejected(ctx):
    """The checks every case relies on reject what a broken probe could write: unparsable or
    non-object JSON, an empty or truncated record, and audio that is missing, silent or carries a
    failed block. A real record of the good mode passes them."""
    f = []
    rc, d, err, run = ctx.run("good")
    good = observed(f, "good", rc, d, err)
    if not good:
        return f
    for text, label in (("{not json", "unparsable"), ("[1, 2]", "a list"), ("{}", "empty"),
                        (json.dumps({"schema_version": 2}), "no fields"),
                        (json.dumps(dict(good, steps=[])), "no steps"),
                        (json.dumps({k: v for k, v in good.items() if k != "reopens"}), "no reopens"),
                        (json.dumps(dict(good, render_errors="0")), "render_errors not an int")):
        path = ctx.tmp / f"bad-{len(f)}-{label.replace(' ', '_')}.json"
        path.write_text(text, encoding="utf-8")
        loaded = load_observations(path)
        check(f, "_invalid" in loaded, f"{label}: accepted as observations")
        check(f, observed([], label, 0, loaded, "") is None, f"{label}: observed() let it through")
    check(f, observation_problem(good) is None, f"the good record is rejected: {observation_problem(good)}")
    # A valid record from a run that exited wrongly is not accepted either (the rt_audio runs and
    # every case that expects exit 0 rely on this).
    check(f, observed([], "exit 1", 1, good, "") is None, "a run that exited 1 was accepted")
    check(f, observed([], "exit 0", 0, good, "") is good, "a good run that exited 0 was refused")
    check(f, wav_coverage_problem(good, run / "out.wav") is None,
          f"the good WAV is rejected: {wav_coverage_problem(good, run / 'out.wav')}")
    wav = (run / "out.wav").read_bytes()
    at = wav.index(b"data") + 8
    one_block = bytes(good["block"] * 2 * 4)
    for body, label in ((wav[:at], "empty WAV"), (wav[:at] + bytes(len(wav) - at), "silent WAV"),
                        (wav[:at] + wav[at:at + (len(wav) - at) // 2], "half the blocks"),
                        (wav[:-len(one_block)], "one block short"),
                        (wav + wav[-len(one_block):], "one block extra"),
                        (wav[:at] + array.array("f", [0.9] * ((len(wav) - at) // 4)).tobytes(), "a 0.9 block")):
        path = ctx.tmp / f"bad-{label.replace(' ', '_')}.wav"
        path.write_bytes(body)
        check(f, wav_coverage_problem(good, path) is not None, f"{label}: accepted")
    return f


@case()
def windowed_cases_skip_without_a_gui_session(ctx):
    """With no GUI session the windowed cases report the ctest skip code, never a pass."""
    f = []
    env = dict(os.environ, EDITOR_AB_FIXTURE_ASSUME_NO_GUI="1")
    p = subprocess.run([sys.executable, __file__, "--windowed", "--probe", ctx.probe, "--fixture", str(ctx.fixture)],
                       env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60)
    check(f, p.returncode == SKIP_NO_GUI and "skipped: no GUI session" in p.stdout,
          f"exit {p.returncode}, output {p.stdout.strip()!r}")
    return f


SAMPLE = Path(__file__).resolve().parent / "footprint-sample.txt"


@case()
def graphics_footprint_reports_how_it_was_read(ctx):
    """The graphics footprint is a measured value only when footprint(1) ran and was understood: a
    known sample sums its graphics lines, output without graphics lines is a measured 0, and a
    failed or unrecognised run reads failed, never a number."""
    f = []
    no_graphics = ctx.tmp / "no-graphics.txt"
    no_graphics.write_text("".join(l for l in SAMPLE.read_text(encoding="utf-8").splitlines(True)
                                   if "(graphics)" not in l), encoding="utf-8")
    cases = [
        ("sample", {"EDITOR_AB_FOOTPRINT_DETAIL": "1", "EDITOR_AB_FOOTPRINT_CMD": f"cat '{SAMPLE}'"}, "ok", (304.12, 4.5)),
        ("zero", {"EDITOR_AB_FOOTPRINT_DETAIL": "1", "EDITOR_AB_FOOTPRINT_CMD": f"cat '{no_graphics}'"}, "ok", (0.0, 0.0)),
        ("exit-1", {"EDITOR_AB_FOOTPRINT_DETAIL": "1", "EDITOR_AB_FOOTPRINT_CMD": "false"}, "failed", (-1, -1)),
        ("garbage", {"EDITOR_AB_FOOTPRINT_DETAIL": "1", "EDITOR_AB_FOOTPRINT_CMD": "echo nothing useful"}, "failed", (-1, -1)),
        ("disabled", {"EDITOR_AB_FOOTPRINT_DETAIL": "0"}, "disabled", (-1, -1)),
    ]
    for label, env, status, (dirty, recl) in cases:
        rc, d, err, _ = ctx.run("good", env_extra=env)
        d = observed(f, label, rc, d, err)
        if not d:
            continue
        check(f, d.get("footprint_detail_requested") is (label != "disabled"),
              f"{label}: footprint_detail_requested {d.get('footprint_detail_requested')!r}")
        for s in d["steps"]:
            got = (s.get("gfx_status"), s.get("gfx_dirty_mb"), s.get("gfx_reclaimable_mb"))
            ok = got[0] == status and abs(got[1] - dirty) < 0.02 and abs(got[2] - recl) < 0.02
            check(f, ok, f"{label}: step {s['name']} read {got!r}, want {(status, dirty, recl)!r}")
    return f


@case()
def empty_samples_have_no_percentiles(ctx):
    """A percentile of an empty sample is left out, never written as 0, and the sample sizes are
    reported: a step with fewer than two screen updates has no frame interval."""
    f = []
    rc, d, err, _ = ctx.run("good")
    d = observed(f, "good", rc, d, err)
    if not d:
        return f
    for s in d["steps"]:
        n, b = s.get("frame_count"), s.get("block_count")
        check(f, isinstance(n, int) and isinstance(b, int), f"{s['name']}: frame_count {n!r} block_count {b!r}")
        if isinstance(n, int) and n < 2:
            check(f, "frame_interval_ms_p95" not in s and "frame_interval_ms_p50" not in s,
                  f"{s['name']}: {n} frames but an interval {s.get('frame_interval_ms_p95')!r}")
        if isinstance(b, int):
            check(f, ("block_cpu_ms_p50" in s) == (b > 0) and ("block_cpu_ms_p99" in s) == (b > 0),
                  f"{s['name']}: {b} blocks, block_cpu_ms_p50 {s.get('block_cpu_ms_p50')!r}")
    closed = step(d, "audio_editor_closed") or {}
    check(f, closed.get("block_count", 0) > 0, f"audio_editor_closed block_count {closed.get('block_count')!r}")
    return f


@case()
def preload_failures_are_reported(ctx):
    """A system library that fails to preload is named in preload_failed, not silently dropped."""
    f = []
    good, bad = "/usr/lib/libz.1.dylib", "/usr/lib/libdoes-not-exist-editor-ab.dylib"
    rc, d, err, _ = ctx.run("good", "--preload", good, "--preload", bad)
    d = observed(f, "good", rc, d, err)
    if d:
        check(f, d.get("preloaded") == [good], f"preloaded {d.get('preloaded')!r}")
        check(f, d.get("preload_failed") == [bad], f"preload_failed {d.get('preload_failed')!r}")
    return f


@case(windowed=True)
def good_editor_reads_clean(ctx):
    """The well-behaved editor: attached, content early from Metal, every resize performed,
    every reopen recorded, frames read back, and nothing drawing after the final close."""
    f = []
    rc, d, err, _ = ctx.run("good", "--check-frames", editor=True, script=GOOD_SCRIPT)
    d = observed(f, "good", rc, d, err)
    if not d:
        return f
    check(f, d.get("attach_ok") is True, f"attach_ok {d.get('attach_ok')!r}")
    fc = d.get("editor_first_content_ms", -1)
    check(f, 0 <= fc < 1500 and d.get("first_content_via") == "metal",
          f"first content {fc} via {d.get('first_content_via')!r}")
    grow = step(d, "grow") or {}
    check(f, grow.get("resize_results") == ["ok"] * 4, f"grow resize_results {grow.get('resize_results')!r}")
    check(f, len(grow.get("resize_step_frames", [])) == 4 and len(grow.get("resize_step_main_ms", [])) == 4,
          f"grow per-step lists {grow.get('resize_step_frames')!r} {grow.get('resize_step_main_ms')!r}")
    check(f, (step(d, "turn") or {}).get("ops") == ["click"], f"turn ops {(step(d, 'turn') or {}).get('ops')!r}")
    check(f, (step(d, "look") or {}).get("ops") == ["watch", "reopen"],
          f"look ops {(step(d, 'look') or {}).get('ops')!r}")
    ro = d.get("reopens", [])
    check(f, len(ro) == 1 and ro[0].get("index") == 0 and ro[0].get("ok") is True
          and ro[0].get("attach_ok") is True and ro[0].get("first_content_ms", -1) >= 0,
          f"reopens {ro!r}")
    of = d.get("opens_frames", {})
    check(f, d.get("check_frames") is True and of.get("frames_observed", 0) > 0
          and of.get("frames_observed", 0) + of.get("frames_unreadable", 0) <= of.get("frames_expected", 0),
          f"opens_frames {of!r}")
    if ro:
        check(f, ro[0].get("frames_observed", 0) > 0, f"reopen frames {ro[0]!r}")
    fin = step(d, "final_close")
    check(f, fin is not None and fin.get("drawables_no_window") == 0,
          f"final_close {fin and {k: fin[k] for k in ('frames', 'presents', 'drawables_no_window')}!r}")
    check(f, d.get("render_errors") == 0, f"render_errors {d.get('render_errors')!r}")
    return f


@case(windowed=True)
def reopen_releases_closed_editors(ctx):
    """A closed editor is gone once the host's pool drains, so layers alive after each close stay
    flat for the well-behaved editor, and still grow for one that really keeps its views."""
    f = []
    script = "label a\nreopen 4 150\n"
    alive, final = {}, {}
    for mode in ("good", "leak_view"):
        rc, d, err, _ = ctx.run(mode, editor=True, script=script)
        d = observed(f, mode, rc, d, err)
        if not d:
            return f
        ro = d["reopens"]
        check(f, len(ro) == 4 and all(r.get("ok") is True for r in ro), f"{mode}: reopens {ro!r}")
        counts = [r.get("layers_alive_after_close") for r in ro]
        # Every reopen must report a count: four missing values would otherwise read as flat.
        if not all(isinstance(c, int) and not isinstance(c, bool) and c >= 0 for c in counts):
            f.append(f"{mode}: layers_alive_after_close not a count for every reopen: {counts!r}")
            return f
        alive[mode] = counts
        final[mode] = d.get("layers_alive_after_final_close")
    good, leak = alive["good"], alive["leak_view"]
    # Nothing of a released editor survives its close, the first open's included, so the
    # well-behaved editor leaves no layer alive after any close; a constant 1 would be a probe
    # holding the first editor.
    check(f, len(good) == 4 and set(good) == {0}, f"good: layers alive after each close {good!r} must all be 0")
    check(f, len(leak) == 4 and leak[-1] >= leak[0] + 3, f"leak_view: layers alive {leak!r} must grow per reopen")
    # The settled count after the final close: 0 for the editor that releases, its kept views for
    # the one that does not (the control).
    check(f, final.get("good") == 0, f"good: layers alive after the final close {final.get('good')!r}, must be 0")
    check(f, isinstance(final.get("leak_view"), int) and final["leak_view"] >= 4,
          f"leak_view: layers alive after the final close {final.get('leak_view')!r}, must count its kept views")
    # An editor whose layer dies 1.2 s after its close is slow, not leaking: the count is followed
    # until it reaches 0, up to 2 s, rather than read as retained once it stops moving.
    rc, d, err, _ = ctx.run("release_late", editor=True, script="label a\nidle 200\n")
    d = observed(f, "release_late", rc, d, err)
    if d:
        check(f, d.get("layers_alive_after_final_close") == 0 and d.get("final_close_settle_ms", 0) >= 1100,
              f"release_late: layers alive {d.get('layers_alive_after_final_close')!r} after "
              f"{d.get('final_close_settle_ms')!r} ms; the layer is released 1.2 s after close")
    return f


@case(windowed=True)
def a_layer_hosting_editor_is_in_the_window(ctx):
    """A view that hosts its own Metal layer is not the layer's delegate; its frames are still
    in the window, so its first open reaches content and none of its drawables count as windowless."""
    f = []
    rc, d, err, _ = ctx.run("hosting_layer", "--check-frames", editor=True, script="label a\n")
    d = observed(f, "hosting_layer", rc, d, err)
    if not d:
        return f
    check(f, d.get("first_content_via") == "metal" and d.get("editor_first_content_ms", -1) >= 0,
          f"first content {d.get('editor_first_content_ms')} via {d.get('first_content_via')!r}")
    no_win = sum(s.get("drawables_no_window", 0) for s in d.get("steps", []) if s.get("name") != "final_close")
    check(f, no_win == 0, f"drawables counted as windowless before close: {no_win}")
    check(f, d.get("opens_frames", {}).get("frames_observed", 0) > 0, f"opens_frames {d.get('opens_frames')!r}")
    # The fallback search is cached per layer, so it must not run once per frame.
    frames = sum(s.get("frames", 0) for s in d.get("steps", []))
    walks = d.get("view_tree_walks", -1)
    check(f, 0 < walks <= 20 and frames > 4 * walks, f"view tree searched {walks} times for {frames} frames")
    return f


@case(windowed=True)
def a_contents_set_editor_reaches_content(ctx):
    """An editor that presents by setting CGImage layer contents (no drawRect:, no drawable) is seen:
    its frames count as cpu_contents and first content is the first non-blank image it set; one that
    only ever sets background images never reaches content through them (the control)."""
    f = []
    rc, d, err, _ = ctx.run("contents_set", editor=True, script="label a\nidle 600\n")
    d = observed(f, "contents_set", rc, d, err)
    if d:
        fc = d.get("editor_first_content_ms", -1)
        check(f, d.get("first_content_via") == "cpu_contents" and 350 <= fc < 1500,
              f"contents_set: first content {fc} via {d.get('first_content_via')!r}")
        n = sum(s.get("cpu_contents", 0) for s in d["steps"])
        check(f, n > 10, f"contents_set: cpu_contents {n}")
    rc, d, err, _ = ctx.run("contents_blank", editor=True, script="label a\nidle 600\n")
    d = observed(f, "contents_blank", rc, d, err)
    if d:
        check(f, d.get("first_content_via") != "cpu_contents",
              f"contents_blank: blank images counted as content ({d.get('first_content_via')!r})")
        # Nor through any other path: an editor that only ever shows background has no first content.
        check(f, d.get("editor_first_content_ms", -1) < 0,
              f"contents_blank: first content {d.get('editor_first_content_ms')} via {d.get('first_content_via')!r}")
    return f


@case(windowed=True)
def contents_first_content_paths(ctx):
    """Content set once before the editor is in a window is seen at attach, and a content image
    followed in the same update by a background-only image on another layer still counts."""
    f = []
    for mode in ("contents_oneshot", "contents_multilayer"):
        rc, d, err, _ = ctx.run(mode, editor=True, script="label a\nidle 300\n")
        d = observed(f, mode, rc, d, err)
        if not d:
            continue
        fc = d.get("editor_first_content_ms", -1)
        check(f, d.get("first_content_via") == "cpu_contents" and 0 <= fc < 300,
              f"{mode}: first content {fc} via {d.get('first_content_via')!r}")
    return f


@case(windowed=True)
def screen_updates_are_counted_once(ctx):
    """frame_count is one per screen update: two contents sets in one update are one frame, and a
    Metal editor's frames are presented frames, no more than its presents."""
    f = []
    rc, d, err, _ = ctx.run("contents_multilayer", editor=True, script="label a\nidle 1000\n")
    d = observed(f, "contents_multilayer", rc, d, err)
    a = step(d, "a") if d else None
    if a:
        sets, frames = a.get("cpu_contents", 0), a.get("frame_count", 0)
        check(f, sets >= 60 and 0.35 * sets <= frames <= 0.65 * sets,
              f"contents_multilayer: {frames} frames for {sets} contents sets (two per update)")
        check(f, a.get("frame_interval_ms_p50", 0) >= 12, f"contents_multilayer: interval p50 {a.get('frame_interval_ms_p50')!r}")
    rc, d, err, _ = ctx.run("good", editor=True, script="label a\nidle 1000\n")
    d = observed(f, "good", rc, d, err)
    a = step(d, "a") if d else None
    if a:
        check(f, 30 <= a.get("frame_count", 0) <= a.get("presents", 0),
              f"good: frame_count {a.get('frame_count')!r} presents {a.get('presents')!r}")
        timed = a.get("metal_updates_presented_time", -1) + a.get("metal_updates_handler_time", -1)
        check(f, timed == a.get("frame_count"), f"good: {timed} Metal updates timed for {a.get('frame_count')!r} frames")
        hz = d.get("refresh_hz") or 60
        check(f, a.get("frame_interval_ms_p50", 0) >= 0.8 * 1000 / hz,
              f"good: interval p50 {a.get('frame_interval_ms_p50')!r} at {hz} Hz")
    return f


@case(windowed=True)
def contents_editors_feed_the_watch(ctx):
    """A CGImage editor's updates reach the watch: none for a static one, frames but no change for
    one that repeats an identical image, and changes for one that animates."""
    f = []
    script = "label a\nidle 600\nlabel look\nwatch 500\n"
    want = {"contents_oneshot": (0, 0, 0), "contents_set": (10, None, 0), "contents_anim": (10, None, 10)}
    for mode, (min_frames, max_frames, min_changed) in want.items():
        rc, d, err, _ = ctx.run(mode, editor=True, script=script)
        d = observed(f, mode, rc, d, err)
        w = step(d, "look") if d else None
        if not w:
            f.append(f"{mode}: no watch step")
            continue
        fr, ch = w.get("watch_frames", -1), w.get("watch_changed", -1)
        if mode == "contents_oneshot":
            check(f, fr == 0 and ch == 0 and w.get("cpu_contents", -1) == 0, f"{mode}: watch {fr}/{ch}")
        elif mode == "contents_set":
            check(f, fr >= min_frames and ch == 0, f"{mode}: identical images read {fr} frames, {ch} changed")
        else:
            check(f, fr >= min_frames and ch >= min_changed, f"{mode}: animating images read {fr} frames, {ch} changed")
    return f


@case(windowed=True)
def drawrect_super_chain_does_not_recurse(ctx):
    """A drawRect: subclass that calls super over a base that also overrides it is drawn once."""
    f = []
    rc, d, err, _ = ctx.run("super_draw", editor=True)
    d = observed(f, "super_draw (a recursing hook crashes)", rc, d, err)
    if d:
        op = step(d, "editor_open") or {}
        check(f, op.get("cpu_draws", 0) > 0, f"cpu_draws {op.get('cpu_draws')!r}")
        check(f, d.get("first_content_via") in ("cpu", "forced") and d.get("editor_first_content_ms", -1) >= 0,
              f"first content {d.get('editor_first_content_ms')} via {d.get('first_content_via')!r}")
    return f


@case(windowed=True)
def cpu_content_is_judged_by_its_pixels(ctx):
    """A CPU editor that draws only background for 700 ms has its first content after that."""
    f = []
    rc, d, err, _ = ctx.run("cpu_late", editor=True)
    d = observed(f, "cpu_late", rc, d, err)
    if d:
        fc = d.get("editor_first_content_ms", -1)
        check(f, fc >= 650 and d.get("first_content_via") in ("cpu", "forced"),
              f"first content {fc} via {d.get('first_content_via')!r}; content appears at 700 ms")
    return f


@case(windowed=True)
def background_renderer_is_counted(ctx):
    """Drawables taken and presented off the main thread count for the step and the open."""
    f = []
    rc, d, err, _ = ctx.run("background_render", "--check-frames", editor=True,
                            script="label a\nidle 300\nlabel b\nidle 300\n",
                            env_extra={"EDITOR_AB_FOOTPRINT_DETAIL": "1"})
    d = observed(f, "background_render", rc, d, err)
    if d:
        # Off-main presents keep coming while footprint(1) runs at each step end; none may land in
        # the step that already ended.
        late = {s["name"]: s.get("presents_after_end") for s in d["steps"] if s.get("presents_after_end") != 0}
        check(f, not late, f"presents recorded after their step ended: {late!r}")
        bad = {s["name"]: s.get("gfx_status") for s in d["steps"] if s.get("gfx_status") != "ok"}
        check(f, not bad and d.get("footprint_detail_requested") is True, f"graphics footprint not measured: {bad!r}")
        op = step(d, "editor_open") or {}
        check(f, op.get("frames", 0) > 0 and op.get("presents", 0) > 0,
              f"editor_open frames {op.get('frames')!r} presents {op.get('presents')!r}")
        check(f, op.get("drawables_no_window") == 0, f"drawables_no_window {op.get('drawables_no_window')!r}")
        check(f, d.get("first_content_via") == "metal" and d.get("editor_first_content_ms", -1) >= 0,
              f"first content {d.get('editor_first_content_ms')} via {d.get('first_content_via')!r}")
        check(f, d.get("opens_frames", {}).get("frames_expected", 0) > 0, f"opens_frames {d.get('opens_frames')!r}")
    return f


RESIZE_SCRIPT = "label grow\nresize 480 360\nlive_resize 400 300 480 360 2 32\n"


@case(windowed=True)
def resize_outcomes_are_reported(ctx):
    """A refused resize reads rejected, an unoffered one unsupported; neither counts frames."""
    f = []
    for mode, want in (("reject_resize", "rejected"), ("fixed_size", "unsupported"), ("good", "ok")):
        rc, d, err, _ = ctx.run(mode, editor=True, script=RESIZE_SCRIPT)
        d = observed(f, mode, rc, d, err)
        if not d:
            continue
        grow = step(d, "grow") or {}
        check(f, grow.get("resize_results") == [want] * 4,
              f"{mode}: resize_results {grow.get('resize_results')!r}")
        n = 4 if want == "ok" else 0
        check(f, len(grow.get("resize_step_frames", [None] * 9)) == n,
              f"{mode}: resize_step_frames {grow.get('resize_step_frames')!r}")
    return f


@case(windowed=True)
def drawing_after_final_close_is_seen(ctx):
    """An editor whose detached layer keeps presenting after close shows it in final_close."""
    f = []
    rc, d, err, _ = ctx.run("draw_after_close", editor=True)
    d = observed(f, "draw_after_close", rc, d, err)
    fin = step(d, "final_close")
    check(f, fin is not None, f"final_close step {fin is not None}")
    if fin:
        check(f, fin.get("drawables_no_window", 0) > 0 and fin.get("presents", 0) > 0,
              f"final_close drawables_no_window {fin.get('drawables_no_window')!r} presents {fin.get('presents')!r}")
    return f


@case(windowed=True)
def blank_and_detached_frames_are_not_content(ctx):
    """Background-only frames, and content from a layer in no window, do not end the wait."""
    f = []
    for mode in ("blank_first_frame", "detached_first_frame"):
        rc, d, err, _ = ctx.run(mode, editor=True)
        d = observed(f, mode, rc, d, err)
        if not d:
            continue
        op = step(d, "editor_open") or {}
        # The planted frames must actually have been presented in the first open, or a late first
        # content proves nothing: the fixture delays its real content by 400 ms either way.
        if mode == "detached_first_frame":
            check(f, op.get("drawables_no_window", 0) > 0,
                  f"{mode}: no drawable from the detached layer in the first open "
                  f"(drawables_no_window {op.get('drawables_no_window')!r})")
        else:
            check(f, op.get("frames", 0) > 0, f"{mode}: no frame presented in the first open")
        fc = d.get("editor_first_content_ms", -1)
        check(f, fc >= 350 and d.get("first_content_via") == "metal",
              f"{mode}: first content {fc} via {d.get('first_content_via')!r}; real content starts at 400 ms")
    return f


@case(windowed=True)
def attach_failure_is_reported(ctx):
    """An editor that refuses its parent window is attach_ok false and exit 4; a reopen that
    fails is still one reopens entry per attempt."""
    f = []
    rc, d, err, _ = ctx.run("attach_fail", editor=True, script="label a\nclick 10 10\n")
    d = observed(f, "attach_fail", rc, d, err, want_rc=4)
    check(f, not d or d["attach_ok"] is False, f"attach_fail: attach_ok {(d or {}).get('attach_ok')!r}")
    rc, d, err, _ = ctx.run("reopen_fail", editor=True, script="label a\nreopen 2 100\n")
    d = observed(f, "reopen_fail", rc, d, err)
    if not d:
        return f
    ro = d["reopens"]
    check(f, d["attach_ok"] is True, f"reopen_fail: first open attach_ok {d['attach_ok']!r}")
    check(f, [r.get("index") for r in ro] == [0, 1]
          and all(r.get("ok") is False and r.get("attach_ok") is False for r in ro),
          f"reopen_fail: every failed attempt must be recorded: {ro!r}")
    return f


def fixture_bundle(path):
    """The fixture's bundle directory, given either the bundle or the executable inside it (the
    ctest passes the executable, which is the build product the test registry can name)."""
    p = Path(path).resolve()
    if p.is_file() and p.parent.name == "MacOS" and p.parent.parent.name == "Contents":
        return p.parent.parent.parent
    return p


SKIP_NO_GUI = 77  # ctest SKIP_RETURN_CODE for the windowed test


def gui_session_problem():
    """Why this process cannot open a window, or None. A windowed case without a logged-in GUI
    session would measure nothing, so it reports a skip, never a pass."""
    if os.environ.get("EDITOR_AB_FIXTURE_ASSUME_NO_GUI"):  # lets the skip path itself be tested
        return "EDITOR_AB_FIXTURE_ASSUME_NO_GUI is set"
    import ctypes
    import ctypes.util
    path = ctypes.util.find_library("CoreGraphics") or \
        "/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics"
    try:
        cg = ctypes.CDLL(path)
    except OSError as e:
        return f"CoreGraphics unavailable: {e}"
    cg.CGSessionCopyCurrentDictionary.restype = ctypes.c_void_p
    session = cg.CGSessionCopyCurrentDictionary()
    if not session:
        return "no window server session for this user"
    ctypes.CDLL(ctypes.util.find_library("CoreFoundation")).CFRelease(ctypes.c_void_p(session))
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--probe", required=True)
    ap.add_argument("--fixture", required=True)
    ap.add_argument("--windowed", action="store_true")
    ap.add_argument("--midi", action="store_true", help="run the MIDI and bus-layout cases")
    ap.add_argument("--case", action="append", default=[])
    args = ap.parse_args()
    names = args.case or [n for n, (_, w, explicit) in CASES.items()
                          if not explicit and w == args.windowed and (n in MIDI_CASES) == args.midi]
    if any(CASES[n][1] for n in names if n in CASES):
        why = gui_session_problem()
        if why:
            print(f"skipped: no GUI session ({why})")
            return SKIP_NO_GUI
    failed = 0
    with tempfile.TemporaryDirectory(prefix="editor-ab-fixture-") as tmp:
        ctx = Ctx(args.probe, fixture_bundle(args.fixture), tmp)
        for name in names:
            fn, _, _ = CASES[name]
            try:
                fails = fn(ctx)
            except Exception as e:  # a crash or timeout in one case must not hide the others
                fails = [f"{type(e).__name__}: {e}"]
            print(("FAIL " if fails else "ok   ") + name)
            for msg in fails:
                print("     " + msg)
            failed += bool(fails)
    if not names:
        print("no cases selected")
        return 1
    print(f"{len(names) - failed}/{len(names)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
