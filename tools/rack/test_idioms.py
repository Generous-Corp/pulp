#!/usr/bin/env python3
"""The patch idiom library, and the three ways it could quietly stop working.

    python3 test_idioms.py

1. An idiom that cannot FAIL is not a check. `idiom_check --self-test` builds
   each idiom's minimal patch, confirms it passes, then makes each documented
   mistake and requires a rejection that names the right thing.
2. An idiom nobody can ASK FOR is unreachable. Resolution is tested on the
   prompts that actually disappointed, including ones that imply an idiom
   without naming it -- the half that would otherwise never be exercised.
3. A vocabulary that renders and never reaches the model is the DSP side's
   old failure. The guard is tested on an unsubstituted contract, which must
   be rejected, and on a good one, which must not.
"""

from __future__ import annotations

import copy
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import idiom_check                                     # noqa: E402
import patch_vocabulary                                # noqa: E402

# Prompts that produced a disappointing patch, and what they mean. Written from
# the complaints rather than from the library, so the library has to serve
# them rather than the other way round.
RESOLUTIONS = [
    ("a krell patch where each note chooses the next one's length", "krell"),
    ("an evolving ambient drone that plays by itself", "wandering-drone"),
    ("a bouncing ball rhythm that slows down as it settles", "bouncing-ball"),
    ("vco oscillator quantied in key of C through an arpeggiator", "quantized-voice"),
    # Implied, not named. Most people do not know the word "krell".
    ("something that plays itself with random note lengths", "krell"),
    ("make a self-playing two-operator FM bell that strikes every two seconds", None),
    ("make a self-playing bass sequence", None),
    ("give me a fat bassline", "sub-bass-voice"),
    ("a patch that keeps changing and never repeats", "wandering-drone"),
    ("make it stay in key", "quantized-voice"),
    ("a wind and rain atmosphere", "noise-texture"),
    ("delay repeats that build on themselves", "feedback-delay-texture"),
    ("a dub-inspired feedback texture", "dub-feedback-texture"),
    ("a tuned marimba roll whose speed I can change", "marimba-roll"),
    ("a playable stereo rhythm with no external audio input", "stereo-spread"),
    ("process external audio through the rack", "external-audio-processing"),
    # Nothing claimed: a request with no idiom must resolve to nothing rather
    # than to whatever matched loosest. A checker that always finds an idiom
    # would gate every patch against something arbitrary.
    ("just make some interesting sounds", None),
    ("Clock a short dry noise burst twice per second with no recognizable melody.", None),
    ("Build a trigger burst that fires a finite run of triggers.", "trigger-burst"),
    ("Make a burst of hits on each trigger.", "trigger-burst"),
    ("Make a drum roll that stops after the trigger train.", "trigger-burst"),
    ("Make a snare drum with a short noise burst.", "snare-drum"),
]




# Patches that were actually generated, kept because a checker is only worth
# what it says about real output. Two disappointed a listener and two did not;
# nothing about the JSON says which, so if the checker cannot separate them it
# is not doing the job it was built for.
#
# The through-a-mult krell earns its place twice over: the first version of the
# check rejected it for routing its random voltage through a multiple, which is
# how people actually patch. A checker that rejects correct work for being
# tidily wired is worse than no checker.
CORPUS = [
    ("krell-plays-one-note.vcv", "krell", False,
     "the envelope's end-of-cycle"),
    ("krell-through-a-mult.vcv", "krell", True, None),
    ("bouncing-ball-never-bounces.vcv", "bouncing-ball", False,
     "end-of-cycle has to retrigger"),
    ("bouncing-ball-correct.vcv", "bouncing-ball", True, None),
    # THE SEQUENCED-VOICE FIXTURES, WHICH NOTHING RAN.
    #
    # Four `.vcv` files sat in regressions/ named for defects they were saved
    # to pin, and no test, script or manifest referenced any of them. A fixture
    # nothing executes asserts nothing: it looks like coverage in a directory
    # listing and is worth exactly as much as an empty file. That is how
    # `sequenced-voice-gated-from-the-clock.vcv` came to be treated as proof of
    # a clock-gated melody while it plays one held note -- nobody had ever run
    # it, so nobody had to notice.
    #
    # WHAT THESE THREE ACTUALLY COVER, measured rather than assumed from their
    # names. They are END-TO-END SMOKE for the sequenced-voice path, not
    # regression pins for the defects they are named after.
    #
    # Both "rejected-over-" files are named for a case-sensitive tag comparison
    # and a missing port role. Re-breaking either does NOT fail them: they are
    # built almost entirely from ForgeModular modules, which carry a
    # cartographed role on every jack and exact-case tags, so neither defect
    # can reach them. Verified by mutation -- making `has_tag` case-sensitive
    # again, and switching the port-role promotion off, both leave all three
    # holding. A blunt mutation (`_module_matches` returning False) does fail
    # all three, so they are not vacuous.
    #
    # Said plainly because the alternative is worse: a fixture whose NAME
    # claims a defect it cannot catch is how somebody comes to believe a
    # subsystem is covered. The defects those names refer to are covered by
    # the "modules everyone actually has" checks below, on Fundamental and
    # Core, which is where they were found.
    ("sequenced-voice-generated-and-plays.vcv", "sequenced-voice", True, None),
    ("sequenced-voice-rejected-over-clock-tag.vcv", "sequenced-voice",
     True, None),
    ("sequenced-voice-rejected-over-pitch-role.vcv", "sequenced-voice",
     True, None),
    # `sequenced-voice-gated-from-the-clock.vcv` is deliberately ABSENT. It
    # fails today, and it SHOULD: its sequencer's pitch lands on the
    # oscillator's Sync jack and every module in it carries `params: []`, so
    # measured it plays 1 note of 1 distinct pitch against a healthy control's
    # 8 and 4. Registering it as an expected failure would pin the wrong thing
    # -- it is a broken fixture, not a regression -- and registering it as a
    # pass would need the idiom widened to accept a patch that does not play.
    # It goes in once it has written step values, and not before.
]


# ---------------------------------------------------------------------------
# the modules everyone actually has
#
# Every check above this line runs against a fixture rack of our own making, or
# against patches built from our own modules -- which carry a cartographed role
# on every jack. Fundamental and Core do not, and they are what a bare Rack
# install contains. So the idioms were proven able to fail on modules nobody
# has, and were never once asked about the modules everybody has.
#
# What that hid: a case-sensitive tag comparison decided Fundamental's ADSR was
# not an envelope, and an unrolled port carried no role at all, so a textbook
# patch was rejected while being told its envelope was missing and its
# oscillators were not summed. Three of a dozen real prompts died there.

VENDOR = os.path.join(HERE, "patch_idioms", "regressions", "vendor_ports.json")

# What each jack CARRIES, written from what the jack is rather than from what
# the code returns. A derivation table checked against itself proves nothing.
PORT_ROLES = [
    ("Fundamental", "VCO", "out", 2, "Audio"),      # Sawtooth
    ("Fundamental", "VCO", "in", 0, "Pitch"),       # 1V/octave pitch
    ("Fundamental", "VCO", "in", 1, "Cv"),          # Frequency modulation
    ("Fundamental", "VCF", "in", 3, "Audio"),       # Audio
    ("Fundamental", "VCF", "in", 0, "Cv"),          # Frequency
    ("Fundamental", "VCF", "out", 0, "Audio"),      # Lowpass filter
    ("Fundamental", "ADSR", "in", 4, "Gate"),       # Gate
    ("Fundamental", "ADSR", "out", 0, "Cv"),        # Envelope
    ("Fundamental", "Mixer", "in", 0, "Audio"),     # Channel 1, on a mixer
    ("Fundamental", "Mixer", "out", 0, "Audio"),    # Mix
    ("Fundamental", "VCA", "in", 0, "Cv"),          # Channel 1 exponential CV
    ("Fundamental", "VCA", "in", 2, "Audio"),       # Channel 1, on a VCA
    ("Fundamental", "SEQ3", "out", 4, "Trigger"),   # Step 1
    ("Fundamental", "SEQ3", "in", 3, "Cv"),         # Steps -- how many, not one
    ("Fundamental", "SEQ3", "in", 1, "Clock"),      # Clock
    ("Fundamental", "Random", "in", 4, "Cv"),       # Trigger probability
    ("Fundamental", "Random", "in", 2, "Trigger"),  # Trigger
    ("Core", "AudioInterface2", "in", 0, "Audio"),  # To "device output 1"
    # The same waveform name means different things on different modules.
    ("Fundamental", "LFO", "out", 0, "Cv"),         # Sine, below hearing
    ("Fundamental", "LFO", "out", 3, "Cv"),         # Square, primarily a CV
    # A clock's jacks are named for musical divisions, and none of those words
    # appears in any role table. Read as plain CVs, the most obvious clock on
    # the machine had no clock output and could not satisfy "the sequencer has
    # to be clocked" -- while its own Reset and Run, which DO name themselves,
    # keep what they said.
    ("AS", "BPMClock", "out", 0, "Cv"),             # Beat, and also a clock
    ("AS", "BPMClock", "out", 4, "Trigger"),        # Reset
    ("AS", "BPMClock", "out", 5, "Trigger"),        # Run
]

# A jack that is honestly more than one thing, and the kinds it must satisfy.
DUAL_ROLE = [
    ("Fundamental", "LFO", "out", 3, ("cv_out", "clock_out", "gate_out")),
    ("AS", "BPMClock", "out", 0, ("cv_out", "clock_out", "gate_out")),
]

# Textbook patches, built from a bare Rack install and nothing else. Each one
# is the patch a person would draw on a napkin for that idiom. The cut names
# EVERY cable that satisfies one requirement -- remove them and the rejection
# must name it. Cutting one of two identical cables proves nothing: the first
# version of this test cut one of a drone's two summing cables and the idiom
# still held, correctly, because the other oscillator was still summed.
def _p(mods, cables):
    return {"modules": [{"id": i + 1, "plugin": p, "model": m}
                        for i, (p, m) in enumerate(mods)],
            "cables": [{"outputModuleId": a, "outputId": b,
                        "inputModuleId": c, "inputId": d}
                       for a, b, c, d in cables]}


AUDIO2 = ("Core", "AudioInterface2")

TEXTBOOK = [
    ("subtractive-voice",
     _p([("Fundamental", "VCO"), ("Fundamental", "VCF"), ("Fundamental", "ADSR"),
         ("Fundamental", "VCA"), ("Fundamental", "LFO"), AUDIO2],
        [(1, 2, 2, 3), (5, 3, 3, 4), (3, 0, 2, 0), (2, 0, 4, 2),
         (3, 0, 4, 0), (4, 0, 6, 0)]),
     (4,), "envelope has to open the amplifier"),

    ("drone-cluster",
     _p([("Fundamental", "VCO"), ("Fundamental", "VCO"),
         ("Fundamental", "Mixer"), AUDIO2],
        [(1, 2, 3, 0), (2, 2, 3, 1), (3, 0, 4, 0)]),
     (0, 1), "oscillators have to be summed"),

    ("vibrato",
     _p([("Fundamental", "LFO"), ("Fundamental", "VCO"), AUDIO2],
        [(1, 0, 2, 1), (2, 2, 3, 0)]),
     (0,), "modulator has to reach the oscillator"),

    ("kick-drum",
     _p([("Fundamental", "LFO"), ("Fundamental", "ADSR"), ("Fundamental", "VCO"),
         ("Fundamental", "VCA"), AUDIO2],
        [(1, 3, 2, 4), (2, 0, 3, 1), (2, 0, 4, 0), (3, 0, 4, 2), (4, 0, 5, 0)]),
     (0,), "something has to trigger it"),

    ("turing-machine",
     _p([("Fundamental", "LFO"), ("Fundamental", "Random"),
         ("Fundamental", "VCO"), AUDIO2],
        [(1, 3, 2, 2), (2, 0, 3, 0), (3, 2, 4, 0)]),
     (0,), "register has to be clocked"),

    ("noise-texture",
     _p([("Fundamental", "Noise"), ("Fundamental", "VCF"),
         ("Fundamental", "LFO"), AUDIO2],
        [(1, 1, 2, 3), (3, 0, 2, 0), (2, 0, 4, 0)]),
     (1,), "filter has to move"),

    ("wandering-drone",
     _p([("Fundamental", "VCO"), ("Fundamental", "VCF"), ("Fundamental", "LFO"),
         ("Fundamental", "LFO"), AUDIO2],
        [(1, 2, 2, 3), (3, 0, 2, 0), (4, 0, 1, 1), (2, 0, 5, 0)]),
     (1,), "modulator has to move the filter"),
]


# A module nobody cartographed used to make its idiom unsatisfiable: a port
# with no name matched no port KIND, so a requirement naming one could never be
# met. The only quantizer a stock Rack has is such a module, so "a bass sound
# that stays in the key of C" was told its quantizer never reached the
# oscillator however it was wired.
#
# (name, cables, holds?, must-mention)
QUANTIZER = [
    ("wired through the quantizer",
     [(1, 0, 2, 0), (2, 0, 3, 0), (3, 2, 4, 0)], True, None),
    # The control. If an unknown port satisfied everything, this would pass
    # too -- and then the rule would be "any patch containing a quantizer".
    ("quantizer present but bypassed",
     [(1, 0, 3, 0), (3, 2, 4, 0)], False, "reach the quantizer"),
    ("quantizer fed but its output unused",
     [(1, 0, 2, 0), (3, 2, 4, 0)], False, "has to be what reaches"),
]


# Four defects that rejected patches a person would call correct, each with
# the case that proves the fix did not simply make the check agreeable.
#
# These are written against REAL jack names and REAL tags rather than
# synthesised ones, which is the gap that let all four through: the idiom
# self-test builds its own modules, so it can only ever prove the checker
# consistent with itself. Every module below is one somebody has installed,
# and the names are what its author typed.
SEQUENCED = [
    # The clock is tagged only `Clock`, and its output is called "Beat".
    # Neither was recognised, so this patch -- which plays a melody, verified
    # by listening -- was rejected for not being clocked.
    ("clocked by a module tagged only Clock", None, True, None),
    # The controls. Each cuts ONE requirement's only cable, and the rejection
    # has to name that requirement rather than any of the others.
    ("the clock cable cut", (5, 0, 1, 1), False, "has to be clocked"),
    ("the pitch cable cut", (1, 1, 2, 0), False, "pitch has to reach"),
    ("the gate cable cut", (1, 4, 3, 4), False, "gate has to fire"),
]

# What each fix must accept, and what it must still refuse. A widening that
# only ever says yes is a rubber stamp, so every row here has a partner.
ROLE_FIXES = [
    # A tag is whatever the author typed, and twelve installed modules type
    # `Clock`. A filter is still not a clock.
    ("a module tagged Clock is a clock", "module", ("clock", ["Clock"]), True),
    ("a filter is not", "module", ("clock", ["Filter"]), False),
    # A pitch CV is the most specific kind of CV. Audio is not a CV.
    ("a Pitch jack satisfies cv_out", "port",
     ("cv_out", "Pitch", "Pitch CV (1V/oct)"), True),
    ("an audio jack does not", "port", ("cv_out", "Audio", "Sawtooth"), False),
    # An oscillator's square is audio however a clock's square is read; a
    # clock retriggering an envelope is the point, a VCO doing it thousands of
    # times a second is the bug that not_ports exists for.
    ("an oscillator's square is not a clock output", "port",
     ("clock_out", "Audio", "Square"), False),
]


def check_fundamental_vco2_wavetable_role() -> int:
    """The installed Fundamental VCO2 Wavetable jack is audio, exactly."""
    import patch as patch_mod

    roles = idiom_check.load_roles()

    def inventory(version="2.6.4", plugin="Fundamental", model="VCO2",
                  tags=None, outputs=None, inputs=None, declared=None):
        module = {"model": model, "tags": tags or ["VCO"],
                  "outputs": outputs if outputs is not None else ["Wavetable"]}
        if inputs is not None:
            module["inputs"] = inputs
        if declared is not None:
            module["roles_out"] = declared
        return {plugin: {"version": version, "modules": {model: module}}}

    cases = [
        ("the measured VCO2 output is audio", inventory(), True),
        ("a wrong tag stays conservative", inventory(tags=["Filter"]), False),
        ("an explicit role wins", inventory(declared=["Cv"]), False),
        ("an LFO tag stays conservative", inventory(tags=["VCO", "LFO"]), False),
        ("a changed version stays conservative", inventory(version="2.6.5"), False),
        ("a wrong manufacturer stays conservative", inventory(plugin="AS"), False),
        ("a different model stays conservative", inventory(model="VCO"), False),
        ("a multi-port output stays conservative",
         inventory(outputs=["Wavetable", "Gate"]), False),
        ("an input stays conservative",
         inventory(outputs=[], inputs=["Wavetable"]), False),
        ("a CV-tagged module stays conservative", inventory(tags=["CV"]), False),
    ]
    bad = 0
    for name, inv, should_match in cases:
        patch_mod._infer_port_roles(inv)
        plugin = next(iter(inv))
        module = inv[plugin]["modules"][next(iter(inv[plugin]["modules"]))]
        inferred = module.get("roles_out")
        got = idiom_check._port_matches(
            "audio_out", inferred, "Wavetable", roles)
        if got != should_match or (should_match and inferred != ["Audio"]):
            print(f"  WRONG  {name}: inferred {inferred!r}, audio_out={got}")
            bad += 1
        else:
            print(f"  ok     {name}")
    return bad


def check_shelves_output_roles() -> int:
    """The six measured Shelves band taps carry audio just like the mix."""
    import patch as patch_mod
    import signal_path

    names = [f"Parametric {n} {band}-pass"
             for n in (1, 2) for band in ("high", "band", "low")] + ["Audio"]
    errors = 0
    for label, change in (
        ("installed", {}),
        ("different pack", {"plugin": "Other"}),
        ("different model", {"model": "Other"}),
        ("different release", {"version": "2.0.1"}),
        ("missing release", {"version": None}),
        ("different layout", {"outputs": list(reversed(names))}),
        ("extra output", {"outputs": names + ["Gain CV"]}),
        ("nonfilter", {"tags": ["Utility"]}),
        ("also an LFO", {"tags": ["Filter", "LFO"]}),
        ("declared roles", {"roles_out": ["Cv"] * 7}),
    ):
        module = {"outputs": names, "inputs": ["Parametric 1 gain", "Audio"],
                  "tags": ["Equalizer", "Filter", "Polyphonic"]}
        module.update({k: v for k, v in change.items() if k in ("outputs", "tags", "roles_out")})
        plugin = change.get("plugin", "AudibleInstruments")
        model = change.get("model", "Shelves")
        inv = {plugin: {"version": change.get("version", "2.0.0"), "modules": {model: module}}}
        patch_mod._infer_port_roles(inv)
        # Mixed Audio/Cv taps would also satisfy CV requirements. Check
        # exact, ordered roles as well as the downstream audio connection set.
        if label == "installed":
            expected = ["Audio"] * 7
        elif "roles_out" in change:
            expected = ["Cv"] * 7
        else:
            expected = ["Audio" if name == "Audio" else "Cv" for name in module["outputs"]]
        taps = {i for i, role in enumerate(expected) if role == "Audio"}
        if (module.get("roles_out") != expected or signal_path.audio_outputs(module) != taps
                or module.get("roles_in") != ["Cv", "Audio"]
                or bool(module.get("roles_out_inferred")) != ("roles_out" not in change)):
            print(f"  WRONG  Shelves {label}: {module!r}, expected outputs {expected}")
            errors += 1
    return errors

# An unremarkable output on a clock is a clock; a jack that names itself keeps
# what it said; and nothing about being a clock changes an INPUT.
CLOCK_INFERENCE = [
    ("Beat", ["Clock"], "out", "Clock", True),
    ("Sixteenths", ["Clock"], "out", "Clock", True),
    ("Reset", ["Clock"], "out", "Trigger", True),
    ("Beat", ["Clock"], "in", "Clock", False),
    ("Sawtooth", ["Oscillator"], "out", "Audio", True),
    ("Sawtooth", ["Oscillator"], "out", "Clock", False),
]


def check_sequenced_voice(idioms) -> int:
    """The user's melodic case, end to end, on modules that really exist."""
    inv = vendor_inventory()
    roles = idiom_check.load_roles()
    mods = [("Fundamental", "SEQ3"), ("Fundamental", "VCO"),
            ("Fundamental", "ADSR"), ("Fundamental", "VCA"),
            ("AS", "BPMClock"), AUDIO2]
    wires = [(1, 1, 2, 0),    # the sequence's pitch reaches the oscillator
             (1, 4, 3, 4),    # its gate fires the envelope
             (5, 0, 1, 1),    # "Beat", on a module tagged only Clock
             (2, 2, 4, 2), (3, 0, 4, 0), (4, 0, 6, 0)]
    bad = 0
    for name, cut, should_hold, expect in SEQUENCED:
        patch = _p(mods, [w for w in wires if w != cut])
        problems = idiom_check.check(patch, inv, idioms["sequenced-voice"],
                                     roles)
        held = not problems
        if held != should_hold:
            print(f"  WRONG  {name}: expected "
                  f"{'holds' if should_hold else 'fails'}, got "
                  f"{'holds' if held else problems}")
            bad += 1
        elif expect and not any(expect in p for p in problems):
            print(f"  WRONG  {name}: failed, but not for {expect!r}: {problems}")
            bad += 1
        else:
            print(f"  ok     {name}")
    return bad


def check_role_fixes() -> int:
    """Each widening accepts what it was widened for and still refuses the rest."""
    roles = idiom_check.load_roles()
    bad = 0
    for name, kind, args, want in ROLE_FIXES:
        if kind == "module":
            role, tags = args
            got = idiom_check._module_matches(role, {"tags": tags}, roles)
        else:
            pk, role, label = args
            got = idiom_check._port_matches(pk, role, label, roles)
        if got != want:
            print(f"  WRONG  {name}: got {got}, wanted {want}")
            bad += 1
    if not bad:
        print(f"  ok     {len(ROLE_FIXES)} role and port rules, each with its "
              f"refusal")

    sys.path.insert(0, HERE)
    import patch as patch_mod
    for label, tags, kind, want_role, should in CLOCK_INFERENCE:
        got = patch_mod.infer_port_role(label, tags, kind)
        holds = want_role in (got if isinstance(got, list) else [got])
        if holds != should:
            print(f"  WRONG  {label!r} on {tags} ({kind}) reads {got!r}; "
                  f"{want_role} should be {should}")
            bad += 1
    if not bad:
        print(f"  ok     {len(CLOCK_INFERENCE)} inferred jack roles")

    # Our own manifest, which is where an explicit role can SUBTRACT capability.
    import json
    with open(os.path.join(
            HERE, "..", "..", "examples", "forge-modular", "modules", "lfo.json"),
            encoding="utf-8") as source:
        lfo = json.load(source)
    with open(os.path.join(
            HERE, "..", "..", "examples", "forge-modular", "modules", "vco.json"),
            encoding="utf-8") as source:
        vco = json.load(source)
    def role_of(doc, name):
        for m in doc["modules"]:
            for o in m.get("outputs", []):
                if o.get("name") == name:
                    r = o.get("role")
                    return r if isinstance(r, list) else [r]
        return []
    if "Clock" not in role_of(lfo, "Square"):
        print("  WRONG  our LFO's square is not a clock, so it cannot clock "
              "our own sequencer while a vendor's identical jack can")
        bad += 1
    elif role_of(vco, "Pulse") != ["Audio"]:
        print("  WRONG  our VCO's pulse is no longer audio-only, so an "
              "oscillator can now be read as a clock")
        bad += 1
    else:
        print("  ok     our LFO's square clocks, and our VCO's pulse does not")
    return bad


def check_unknown_ports(idioms) -> int:
    inv = vendor_inventory()
    roles = idiom_check.load_roles()
    mods = [("Fundamental", "LFO"), ("Fundamental", "Quantizer"),
            ("Fundamental", "VCO"), ("Core", "AudioInterface2")]
    bad = 0

    # The premise. If somebody cartographs the Quantizer these cases stop
    # testing what they were written for, and should be moved to a module that
    # still has no map rather than quietly passing for a new reason.
    entry = inv["Fundamental"]["modules"]["Quantizer"]
    if entry.get("inputs") or entry.get("outputs"):
        print("  WRONG  Fundamental/Quantizer now has a port map, so these "
              "cases no longer test an uncartographed module")
        return 1

    for name, wires, should_hold, expect in QUANTIZER:
        patch = _p(mods, wires)
        unchecked: list = []
        problems = idiom_check.check(patch, inv, idioms["quantized-voice"],
                                     roles, unchecked)
        held = not problems
        if held != should_hold:
            print(f"  WRONG  {name}: expected {'holds' if should_hold else 'fails'},"
                  f" got {'holds' if held else problems}")
            bad += 1
            continue
        if expect and not any(expect in p for p in problems):
            print(f"  WRONG  {name}: failed, but not for {expect!r}: {problems}")
            bad += 1
            continue
        # A hold that rested on an unreadable jack has to SAY so. Silence
        # would make "every jack was verified" and "one could not be looked
        # at" the same sentence.
        if should_hold and not unchecked:
            print(f"  WRONG  {name}: held without admitting the quantizer's "
                  f"jacks could not be checked")
            bad += 1
            continue
        print(f"  ok     {name}")
    return bad


def vendor_inventory() -> dict:
    """A rack holding only what a bare Rack install has, from the recording."""
    import json
    sys.path.insert(0, HERE)
    import patch as patch_mod
    with open(VENDOR, encoding="utf-8") as source:
        doc = json.load(source)
    inv = {p: {"name": p, "brand": "", "version": "",
               "modules": {k: dict(v) for k, v in pv["modules"].items()}}
           for p, pv in doc["plugins"].items()}
    patch_mod._infer_port_roles(inv)
    return inv


def check_vendor_freshness() -> int:
    """The recording still describes the plugins, when there are plugins here.

    A fixture that has drifted from the thing it stands for is worse than no
    fixture: it keeps passing while the product breaks.
    """
    import json
    sys.path.insert(0, HERE)
    import patch as patch_mod
    live = patch_mod.inventory()
    if not any(p in live for p in ("Fundamental", "Core")):
        print("  --     no Rack install here, so the recording cannot be "
              "checked against one (it is still what the tests above used)")
        return 0
    with open(VENDOR, encoding="utf-8") as source:
        doc = json.load(source)
    drift = []
    for pslug, pv in doc["plugins"].items():
        have = live.get(pslug, {}).get("modules", {})
        if not have:
            continue
        for mslug, rec in pv["modules"].items():
            real = have.get(mslug)
            if real is None:
                drift.append(f"{pslug}/{mslug} is no longer installed")
                continue
            if sorted(real.get("tags") or []) != sorted(rec.get("tags") or []):
                drift.append(f"{pslug}/{mslug} tags changed")
            for key in ("inputs", "outputs"):
                if rec.get(key) and real.get(key) and real[key] != rec[key]:
                    drift.append(f"{pslug}/{mslug} {key} changed")
    if drift:
        for d in drift[:6]:
            print(f"  WRONG  the recording is stale: {d}")
        print("         re-record with: python3 test_idioms.py --capture-vendor")
        return 1
    print(f"  ok     the recording still matches the plugins installed here")
    return 0


def check_vendor(idioms) -> int:
    import copy
    inv = vendor_inventory()
    roles = idiom_check.load_roles()
    bad = 0

    for plug, model, kind, idx, want in PORT_ROLES:
        got = idiom_check._port_info(inv, {"plugin": plug, "model": model},
                                     kind, idx)[0]
        primary = got[0] if isinstance(got, list) else got
        if primary != want:
            print(f"  WRONG  {plug}/{model} {kind}{idx} reads as {got!r}, "
                  f"not {want!r}")
            bad += 1
    if not bad:
        print(f"  ok     {len(PORT_ROLES)} vendor jacks are read as what they are")

    for plug, model, kind, idx, kinds in DUAL_ROLE:
        got = idiom_check._port_info(inv, {"plugin": plug, "model": model},
                                     kind, idx)
        missed = [k for k in kinds
                  if not idiom_check._port_matches(k, got[0], got[1], roles)]
        if missed:
            print(f"  WRONG  {plug}/{model} {kind}{idx} is {got[0]!r}, which "
                  f"cannot serve as {missed}")
            bad += 1
        else:
            print(f"  ok     {plug}/{model} {kind}{idx} serves as "
                  f"{', '.join(kinds)}")

    for slug, patch, cuts, expect in TEXTBOOK:
        problems = idiom_check.check(patch, inv, idioms[slug], roles)
        if problems:
            print(f"  WRONG  the textbook {slug}, built from a bare Rack "
                  f"install, is rejected: {problems}")
            bad += 1
            continue
        # Break it on purpose. A requirement nobody has watched reject
        # anything is indistinguishable from one that cannot.
        broken = copy.deepcopy(patch)
        broken["cables"] = [c for i, c in enumerate(broken["cables"])
                            if i not in cuts]
        got = idiom_check.check(broken, inv, idioms[slug], roles)
        if not got:
            print(f"  WRONG  {slug} still holds with cable(s) {cuts} cut — the "
                  f"requirement cannot fail on real modules")
            bad += 1
        elif not any(expect in g for g in got):
            print(f"  WRONG  {slug} rejected the cut, but not for "
                  f"{expect!r}: {got}")
            bad += 1
        else:
            print(f"  ok     {slug:<20} holds, and names the cut cable")
    return bad


def check_corpus(idioms) -> int:
    import json
    sys.path.insert(0, HERE)
    import patch as patch_mod
    inv = patch_mod.inventory()
    bad = 0
    for name, slug, should_hold, expect in CORPUS:
        path = os.path.join(HERE, "patch_idioms", "regressions", name)
        if not os.path.exists(path):
            print(f"  WRONG  {name} is missing — the regression cannot run")
            bad += 1
            continue
        with open(path, encoding="utf-8") as source:
            patch = json.load(source)
        # A patch naming modules this machine does not have is not a verdict on
        # the checker. The M5 runs a plugin build eight modules older than this
        # checkout, so the krell's low-pass gate simply is not there -- and the
        # idiom then reports, perfectly correctly, that nothing opens the
        # amplifier. Reported as what it is, or the next person debugs a
        # checker that is working.
        missing = sorted({m.get("model") for m in patch.get("modules", [])
                          if m.get("model") not in
                          inv.get(m.get("plugin"), {}).get("modules", {})})
        if missing:
            print(f"  --     {name}: skipped, this machine has no "
                  f"{', '.join(missing)} — its plugin build is older than "
                  f"these patches")
            continue
        problems = idiom_check.check(patch, inv, idioms[slug])
        held = not problems
        if held != should_hold:
            print(f"  WRONG  {name}: expected {'holds' if should_hold else 'fails'}, "
                  f"got {'holds' if held else problems}")
            bad += 1
            continue
        # Failing for the wrong reason is its own bug: a check that rejected
        # everything would score perfectly on the two that should fail.
        if expect and not any(expect in p for p in problems):
            print(f"  WRONG  {name}: failed, but not for {expect!r}: {problems}")
            bad += 1
            continue
        print(f"  ok     {name:<34} {'holds' if held else 'rejected, and names why'}")
    return bad


def capture_vendor() -> int:
    """Re-record the vendor metadata from the Rack install on this machine."""
    import json
    sys.path.insert(0, HERE)
    import patch as patch_mod
    live = patch_mod.inventory()
    missing = [p for p in ("Fundamental", "Core") if p not in live]
    if missing:
        print(f"cannot record: {', '.join(missing)} is not installed here")
        return 2
    doc = json.load(open(VENDOR))
    doc["captured_from"] = {p: live[p].get("version", "")
                            for p in doc["plugins"]}
    for pslug, pv in doc["plugins"].items():
        mods = {}
        for mslug, e in sorted(live[pslug]["modules"].items()):
            rec = {"name": e.get("name"), "tags": e.get("tags") or []}
            for key in ("inputs", "outputs"):
                if e.get(key):
                    rec[key] = e[key]
            mods[mslug] = rec
        pv["modules"] = mods
    json.dump(doc, open(VENDOR, "w"), indent=1)
    print(f"recorded {sum(len(p['modules']) for p in doc['plugins'].values())} "
          f"modules to {VENDOR}")
    return 0


# ---------------------------------------------------------------------------
# the library's own lint, broken on purpose
#
# `library_problems` is the only check here that examines the RECORDS rather
# than a patch, and it is the one most likely to quietly stop working: it
# passes on a clean library, and a clean library is exactly what it would
# report if it had been disabled. So each rule is given a library with that one
# fault deliberately made in it, and has to name the right thing.
#
# The faults are made on a COPY loaded in memory. Nothing on disk is touched.

def _mutate(fn):
    """A copy of the real library with one thing wrong with it."""
    import copy
    idioms = copy.deepcopy(idiom_check.load_idioms())
    fn(idioms)
    return idioms


def _drop(d: dict, key: str):
    d.pop(key, None)


LINT_CASES = [
    ("a kind nobody defined",
     lambda i: i["vibrato"].__setitem__("kind", "halfway"),
     "which is not one of"),

    ("a fragment in a slot that does not exist",
     lambda i: i["portamento"].__setitem__("slot", "vibes"),
     "not one of"),

    ("a fragment demanding the audible tail",
     lambda i: i["portamento"]["topology"].append(
         {"id": "heard", "from_module": "audio_oscillator",
          "from_port": "audio_out", "to_module": "output",
          "to_port": "audio_in", "describe": "reaches the interface"}),
     "belongs to the host"),

    ("a fragment decorating an idiom that was renamed away",
     lambda i: i["delayed-vibrato"].__setitem__("hosts", ["subtractive-voyce"]),
     "which is not an idiom"),

    ("a fragment decorating another fragment",
     lambda i: i["delayed-vibrato"].__setitem__("hosts", ["portamento"]),
     "itself a fragment"),

    ("two records claiming one phrase",
     lambda i: i["krell"]["names"].append("portamento"),
     "both claim the phrase"),

    ("two records asserting the same structure",
     lambda i: i.__setitem__("krell-again", dict(i["krell"], slug="krell-again",
                                                 names=["krell again"])),
     "asserts exactly the structure"),

    ("a non-boolean substitution policy",
     lambda i: i["acid-voice"].__setitem__("substitutable", "sometimes"),
     "non-boolean substitutable"),

    ("a non-boolean measured-behaviour policy",
     lambda i: i["acid-voice"].__setitem__(
         "require_measured_behaviour", "eventually"),
     "non-boolean require_measured_behaviour"),

    ("a hard modifier naming no known module role",
     lambda i: i["acid-voice"]["hard_modifiers"][0].__setitem__(
         "role", "magic_box"),
     "unknown role"),

    ("a hard modifier with no exact count",
     lambda i: i["acid-voice"]["hard_modifiers"][0].__setitem__(
         "exactly", "one"),
     "invalid exact count"),

    ("an intrinsic exact count naming no known module role",
     lambda i: i["acid-voice"]["exactly"].__setitem__("magic_box", 1),
     "exact count for unknown role"),

    ("an intrinsic exact count that is not a count",
     lambda i: i["acid-voice"]["exactly"].__setitem__("sequencer", "one"),
     "invalid exact count"),

    ("a distinct-lane group naming no topology requirement",
     lambda i: i["acid-voice"]["distinct_source_lanes"][0][
         "requirements"].append("imaginary-lane"),
     "names unknown requirement"),

    ("an axis that does not say what moves along it",
     lambda i: _drop(i["vibrato"]["axis"], "set_by"),
     "what control moves along it"),

    ("an axis pointing at an idiom that is not on it",
     lambda i: i["vibrato"]["axis"]["neighbours"].__setitem__("more", "krell"),
     "is on None"),

    ("two records claiming one position on an axis",
     lambda i: i["fm-voice"]["axis"].__setitem__(
         "position", i["vibrato"]["axis"]["position"]),
     "claim the same position"),

    ("a calibration predicting a number the gate does not report",
     lambda i: i["filter-ping"]["listen_for"]["expect"][0].__setitem__(
         "field", "onsets.groove"),
     "the gate does not measure"),

    # The load-bearing one. A calibration says what a technique should sound
    # like; the idiom's own behaviour flags say what the gate will demand of
    # it. Both are guesses, and two guesses about the same number that cannot
    # both be true is a fact about the library nobody had to listen to find.
    ("a calibration that contradicts the idiom's own behaviour flag",
     lambda i: i["additive-partials"]["listen_for"]["expect"].append(
         {"field": "onsets.per_second", "op": ">=", "value": 4.0,
          "why": "deliberately at odds with `sustained`"}),
     "cannot both be satisfied"),

    ("a forbidden connection with no control that ever patches one",
     lambda i: i["self-oscillating-filter-voice"].__setitem__(
         "common_mistakes",
         [m for m in i["self-oscillating-filter-voice"]["common_mistakes"]
          if m.get("do") != "wire"]),
     "holds by default"),

    ("a same-instance role with no role-specific split control",
     lambda i: i["dub-feedback-texture"].__setitem__(
         "common_mistakes",
         [m for m in i["dub-feedback-texture"]["common_mistakes"]
          if m.get("do") != "split_role_instance" or
          m.get("module") == "mixer"]),
     "one delay instance"),

    ("a same-instance group repeating one requirement",
     lambda i: i["dub-feedback-texture"]["same_role_instance_groups"][0]
     .__setitem__("requirements", ["dub-source", "dub-source"]),
     "fewer than two distinct requirements"),

    ("a same-instance group with a non-string requirement id",
     lambda i: i["dub-feedback-texture"]["same_role_instance_groups"][0]
     ["requirements"].append(["dub-source"]),
     "non-string requirement id"),

    ("a same-instance group with scalar requirements",
     lambda i: i["dub-feedback-texture"]["same_role_instance_groups"][0]
     .__setitem__("requirements", 7),
     "requirements must be a list"),

    ("a same-instance group with object requirements",
     lambda i: i["dub-feedback-texture"]["same_role_instance_groups"][0]
     .__setitem__("requirements", {"dub-source": 1, "dub-output": 2}),
     "requirements must be a list"),

    ("two same-instance records hiding behind requirement order",
     lambda i: i.__setitem__(
         "dub-feedback-texture-again",
         dict(i["dub-feedback-texture"], slug="dub-feedback-texture-again",
              names=["dub feedback texture again"],
              same_role_instance_groups=[
                  dict(group, requirements=list(reversed(group["requirements"])))
                  for group in reversed(
                      i["dub-feedback-texture"]["same_role_instance_groups"])])),
     "asserts exactly the structure"),
]


def check_library_lint() -> int:
    roles = idiom_check.load_roles()
    bad = 0
    if idiom_check.library_problems(idiom_check.load_idioms(), roles):
        print("  WRONG  the library as shipped does not pass its own lint")
        bad += 1
    for name, break_it, expect in LINT_CASES:
        got = idiom_check.library_problems(_mutate(break_it), roles)
        if not got:
            print(f"  WRONG  {name}: the lint said nothing")
            bad += 1
        elif not any(expect in g for g in got):
            print(f"  WRONG  {name}: the lint complained, but not about "
                  f"{expect!r}: {got}")
            bad += 1
        else:
            print(f"  ok     {name}")
    return bad


def check_fragments() -> int:
    """A fragment is composable, askable, and recognised inside a whole patch.

    Three claims the fragment schema makes that nothing else here tests. The
    third is the one that matters: a fragment that cannot be found in a patch
    that contains it is a record the checker will never once consult.
    """
    idioms = idiom_check.load_idioms()
    roles = idiom_check.load_roles()
    inv = vendor_inventory()
    bad = 0

    frags = idiom_check.fragments(idioms)
    if len(frags) < 10:
        print(f"  WRONG  only {len(frags)} fragments; the composable half of "
              f"the library did not load")
        bad += 1
    else:
        print(f"  ok     {len(frags)} fragments load, "
              f"{len(idiom_check.wholes(idioms))} whole patches")

    # Askable. A fragment reached by NAME may gate, exactly as a whole idiom
    # does -- "add a glide" is a request with a checkable answer.
    for prompt, want in [("give it some portamento", "portamento"),
                         ("add a delayed vibrato to the lead", "delayed-vibrato"),
                         ("sequence the brightness instead of the pitch",
                          "timbre-sequencing")]:
        got = idiom_check.resolve_intent(prompt, idioms)
        if got.slug != want:
            print(f"  WRONG  {prompt!r} resolved to {got.slug!r}, not {want!r}")
            bad += 1
        elif not got.gating:
            print(f"  WRONG  {prompt!r} named {want} and still cannot gate")
            bad += 1
        else:
            print(f"  ok     {want:<20} <- {prompt[:44]}")

    # Recognised inside a host. A textbook subtractive voice built from a bare
    # Rack install, with a slew put in the pitch line: the host still holds,
    # and the fragment is FOUND rather than having to be asked for.
    #
    # The control is the same patch without the slew. If the fragment were
    # reported either way, "carries a portamento" would mean nothing.
    def voice(with_glide: bool):
        # Fundamental's only slew limiter is `Process`, which the recording
        # has no port map for -- so this doubles as the case where a fragment
        # is recognised through a module nobody has cartographed.
        mods = [("Fundamental", "SEQ3"), ("Fundamental", "VCO"),
                ("Fundamental", "VCF"), ("Fundamental", "ADSR"),
                ("Fundamental", "VCA"), ("Fundamental", "LFO"),
                ("Fundamental", "Process"), AUDIO2]
        wires = [(1, 4, 4, 4),      # Step 1 fires the envelope
                 (6, 3, 1, 1),      # the LFO's square clocks the sequencer
                 (2, 2, 3, 3),      # sawtooth into the filter
                 (4, 0, 5, 0),      # envelope opens the amplifier
                 (3, 0, 5, 2),      # filter through the amplifier
                 (5, 0, 8, 0)]      # and out
        wires += ([(1, 1, 7, 0), (7, 0, 2, 0)] if with_glide
                  else [(1, 1, 2, 0)])
        return _p(mods, wires)

    for with_glide in (True, False):
        patch = voice(with_glide)
        held = not idiom_check.check(patch, inv, idioms["sequenced-voice"], roles)
        found = idiom_check.fragments_present(patch, inv, idioms, roles)
        if not held:
            print(f"  WRONG  the host voice does not hold with_glide="
                  f"{with_glide}: "
                  f"{idiom_check.check(patch, inv, idioms['sequenced-voice'], roles)}")
            bad += 1
        elif ("portamento" in found) != with_glide:
            print(f"  WRONG  with_glide={with_glide} but the fragments found "
                  f"were {found}")
            bad += 1
        else:
            print(f"  ok     a sequenced voice {'with' if with_glide else 'without'}"
                  f" a glide {'is' if with_glide else 'is not'} reported as "
                  f"carrying portamento")
    return bad


# ---------------------------------------------------------------------------
# the anchor check, broken on purpose
#
# This is the check that decides whether a published notice may say "derived
# from". It has exactly the failure mode it exists to prevent: a run that
# demotes nothing looks identical whether every citation is honest or the
# checker is inert, and we have no independent way to know which. So it is
# given citations that are definitely false and required to catch each one.
#
# Every case runs against a throwaway copy of the library and a throwaway
# corpus. Nothing on disk in the repo is touched.

def _sandbox(idioms: list, docs: dict, pages: dict | None = None):
    """(idiom_dir, corpus_dir) holding exactly what a case needs."""
    import json
    import tempfile
    root = tempfile.mkdtemp(prefix="pulp-prov-")
    idir = os.path.join(root, "patch_idioms")
    cdir = os.path.join(root, "corpus")
    os.makedirs(idir)
    os.makedirs(cdir)
    with open(os.path.join(idir, "cases.json"), "w") as f:
        json.dump({"family": "texture", "idioms": idioms}, f, indent=2)
    for name, body in docs.items():
        with open(os.path.join(cdir, name), "w") as f:
            f.write(body)
    for book, numbered in (pages or {}).items():
        d = os.path.join(cdir, "pages", book)
        os.makedirs(d)
        for n, body in numbered.items():
            with open(os.path.join(d, f"index-{n}_1.png"), "wb") as f:
                f.write(body)
    return idir, cdir


def _swept(idioms: list, docs: dict, write: bool = True, pages: dict | None = None):
    """Run the anchor check over a sandbox, and give back what it decided."""
    import json
    import provenance_check as pc
    idir, cdir = _sandbox(idioms, docs, pages)
    # EVERY path the sweep touches, not just the ones it obviously touches.
    # KNOWLEDGE_DIR was added later and missed here, so these sandboxed runs
    # swept the real knowledge base against an empty corpus, in write mode, and
    # deleted its anchors. A sandbox that covers most of the inputs is not a
    # sandbox.
    old = pc.IDIOM_DIR, pc.CORPUS, pc.KNOWLEDGE_DIR
    pc.IDIOM_DIR, pc.CORPUS = idir, cdir
    pc.KNOWLEDGE_DIR = os.path.join(idir, "no-knowledge-here")
    try:
        counts, demoted = pc.sweep(write=write)
        with open(os.path.join(idir, "cases.json")) as f:
            after = {i["slug"]: i for i in json.load(f)["idioms"]}
    finally:
        pc.IDIOM_DIR, pc.CORPUS, pc.KNOWLEDGE_DIR = old
    return counts, demoted, after


REAL = "the modulator has to reach the oscillator's frequency input and nothing else"
DOCS = {"part-99.md": f"Some preamble. {REAL}. Some more text.",
        "other.md": "An entirely unrelated document about kettle drums."}


def _entry(slug, **over):
    base = {"slug": slug, "names": [slug], "is": "x" * 50,
            "sounds_right_when": "y", "source": "a source sentence",
            "provenance": "read",
            "anchor": {"doc": "part-99.md", "quote": REAL},
            "topology": [], "common_mistakes": []}
    base.update(over)
    return base


def check_provenance() -> int:
    import provenance_check as pc
    bad = 0

    # The shipped library, as it stands, against the real corpus.
    if pc.main(["provenance_check.py", "--check"]) != 0:
        print("  WRONG  the library as shipped has a `read` citation that does "
              "not verify")
        bad += 1
    else:
        print("  ok     every shipped `read` citation verifies")

    CASES = [
        ("a quote that is nowhere in the corpus",
         _entry("invented", anchor={"doc": "part-99.md",
                                    "quote": "the oscillator has to reach the "
                                             "envelope's decay input, which it "
                                             "never does"}),
         "does not occur"),
        ("a real quote attributed to the wrong document",
         _entry("misattributed", anchor={"doc": "other.md", "quote": REAL}),
         "does not occur"),
        ("a document that is not in the corpus at all",
         _entry("unfetched", anchor={"doc": "strange-chapter-4.md",
                                     "quote": REAL}),
         "not in the corpus"),
        # A paraphrase is the interesting one: it is what an honest but
        # remembered citation looks like, and it must not pass.
        ("a paraphrase rather than a quote",
         _entry("remembered", anchor={"doc": "part-99.md",
                                      "quote": "the modulator must reach the "
                                               "oscillator's frequency input "
                                               "and nothing more"}),
         "does not occur"),
        ("a quote too short to identify a passage",
         _entry("threadbare", anchor={"doc": "part-99.md", "quote": "the "
                                                                    "modulator"}),
         "short enough"),
        ("a `read` claim with no anchor at all",
         _entry("bare", anchor=None),
         "no anchor"),
    ]
    for name, entry, expect in CASES:
        if entry["anchor"] is None:
            del entry["anchor"]
        counts, demoted, after = _swept([entry], DOCS)
        if not demoted:
            print(f"  WRONG  {name}: the check passed it")
            bad += 1
        elif not any(expect in d for d in demoted):
            print(f"  WRONG  {name}: demoted, but not for {expect!r}: {demoted}")
            bad += 1
        elif after[entry["slug"]].get("provenance") != "canon":
            print(f"  WRONG  {name}: reported but not rewritten on disk")
            bad += 1
        elif "anchor" in after[entry["slug"]]:
            print(f"  WRONG  {name}: demoted to canon and kept its anchor")
            bad += 1
        else:
            print(f"  ok     {name}")

    # ── the other kind of book ───────────────────────────────────────────────
    # A book of page images cannot be quoted, so it is anchored by page and by
    # the hash of that page. Everything below is a way of pointing at a page
    # without having opened the book, and each has to be caught -- otherwise
    # `read` would mean "wrote down a number", and the image half of the
    # library would be the easiest place in it to invent a citation.
    import hashlib                                       # noqa: PLC0415
    PAGES = {"picturebook": {20: b"page twenty's pixels",
                             75: b"page seventy-five's pixels"}}
    def _sha(n):
        return hashlib.sha256(PAGES["picturebook"][n]).hexdigest()

    def _img(slug, **over):
        a = {"doc": "picturebook", "page": 20, "sha256": _sha(20),
             "shows": "a panel diagram captioned with a musical intent"}
        a.update(over.pop("anchor", {}))
        return _entry(slug, anchor=a, **over)

    IMAGE_CASES = [
        ("a page the book does not have",
         _img("overrun", anchor={"page": 999}), "no such page"),
        ("a page that exists, hashed as a different page",
         _img("wrong-page", anchor={"sha256": _sha(75)}), "not the one whose hash"),
        ("a page number with no hash of the page",
         _img("bare-locator", anchor={"sha256": None}), "no sha256"),
        ("a page anchor that does not say what the page shows",
         _img("mute", anchor={"shows": "a diagram"}), "without saying what the page shows"),
        ("an image-sourced record claiming a quote",
         _entry("miscast", anchor={"doc": "picturebook", "quote": REAL}),
         "not in the corpus"),
        ("a text-sourced record claiming a page",
         _entry("misfiled", anchor={"doc": "part-99.md", "page": 20,
                                    "sha256": _sha(20),
                                    "shows": "a panel diagram of something"}),
         "not in the corpus"),
        ("an anchor that is both a quote and a page",
         _entry("hedged", anchor={"doc": "picturebook", "page": 20,
                                  "sha256": _sha(20), "quote": REAL,
                                  "shows": "a panel diagram of something"}),
         "neither a quote nor a page"),
    ]
    for name, entry, expect in IMAGE_CASES:
        if entry["anchor"].get("sha256", "keep") is None:
            del entry["anchor"]["sha256"]
        counts, demoted, after = _swept([entry], DOCS, pages=PAGES)
        if not demoted:
            print(f"  WRONG  {name}: the check passed it")
            bad += 1
        elif not any(expect in d for d in demoted):
            print(f"  WRONG  {name}: demoted, but not for {expect!r}: {demoted}")
            bad += 1
        else:
            print(f"  ok     {name}")

    # And an image citation that IS honest must survive, or the seven above
    # would be satisfied by a check that rejects every page anchor there is.
    counts, demoted, after = _swept([_img("looked-at-it")], DOCS, pages=PAGES)
    if demoted or after["looked-at-it"]["provenance"] != "read":
        print(f"  WRONG  an honest page citation was demoted: {demoted}")
        bad += 1
    else:
        print("  ok     a page citation that is true survives")

    # The control. A citation that IS true must survive, or the check would
    # score perfectly by demoting everything.
    counts, demoted, after = _swept([_entry("honest")], DOCS)
    if demoted or after["honest"]["provenance"] != "read":
        print(f"  WRONG  a true citation was demoted: {demoted}")
        bad += 1
    else:
        print("  ok     a citation that is true survives")

    # A fresh clone has no corpus. Treating that as "the citation is false"
    # would delete every verified citation in the library on first run.
    counts, demoted, after = _swept([_entry("honest")], {})
    if demoted or after["honest"]["provenance"] != "read":
        print("  WRONG  an absent corpus demoted a citation nobody could check")
        bad += 1
    else:
        print("  ok     an absent corpus demotes nothing")
    return bad


# A file may be named for what it CONTAINS, never for where it came from.
# Two files here were called patchbook_2600.json and synth_secrets.json, and a
# name like that implies the file holds that work. It does not -- the sentences
# and the structures are ours -- but the name invites exactly the assumption we
# have gone to trouble to make false, and a directory listing is the first thing
# an audit reads. Provenance belongs in the record, where it is checkable and
# feeds the notice; in a filename it is decorative and misleading.
#
# Fragments, not whole names, so a future `strange_techniques.json` is caught
# too. `karplus-strong` as a SLUG is fine and deliberately absent: that is the
# standard technical name of an algorithm, the way any textbook writes it.
FORBIDDEN_IN_FILENAMES = (
    "strange", "welsh", "roads", "reid", "bjorn", "meyer", "elsea",
    "synth_secrets", "synthsecrets", "patch_tweak", "patchtweak",
    "cookbook", "patchbook", "sos", "soundonsound", "arp", "2600",
    "buchla", "serge", "moog", "behringer", "korg", "bjooks",
)


def check_filenames() -> int:
    bad = 0
    for root in ("patch_idioms", os.path.join("knowledge", "technique")):
        path = os.path.join(HERE, root)
        if not os.path.isdir(path):
            continue
        for name in sorted(os.listdir(path)):
            stem = os.path.splitext(name)[0].lower()
            hit = [w for w in FORBIDDEN_IN_FILENAMES
                   if w in stem.replace("-", "_")]
            if hit:
                print(f"  WRONG  {root}/{name} is named after a source "
                      f"({', '.join(hit)}); name a file for what it contains "
                      f"and leave provenance in the record")
                bad += 1
    if not bad:
        print("  ok     no file is named after a work or a publisher")
    return bad


def check_multi_idiom() -> int:
    """A request with several right answers, and the one that must still fail.

    From a real run: "a highly melodic patch using cv funk modules" matched
    four idioms, was gated on one, failed that one's requirement five times and
    produced nothing. Three routes to exactly what was asked for were never
    mentioned to the model.

    The fix is any-of gating over the alternatives, and the whole risk in it is
    that any-of is a weaker gate. It is not, and that is what most of this
    tests: every alternative still has to hold in full, and the drone that
    prompted the gate in the first place satisfies none of them.
    """
    idioms = idiom_check.load_idioms()
    roles = idiom_check.load_roles()
    inv = idiom_check._fixture_inventory(roles)
    bad = 0

    # Alternatives are recognised, and composable idioms are NOT swept into
    # them. The base rate matters: a classifier that says "alternatives" for
    # everything would pass the first four of these and be useless.
    KIN = [
        ("sequenced-voice", "sample-and-hold-melody", True),
        ("sequenced-voice", "turing-machine", True),
        ("sample-and-hold-melody", "self-clocked-melody", True),
        # Two drums are an arrangement, not two answers -- you use two
        # amplifiers. The first version of this classifier got this wrong,
        # because it asked whether the fixture could build both at once and the
        # fixture has one module per role.
        ("kick-drum", "hi-hat", False),
        ("sub-bass-voice", "reverb-wash", False),
        ("drone-cluster", "shimmer", False),
    ]
    for a, b, want in KIN:
        got = b in idiom_check.alternatives_to(a, idioms, roles)
        if got != want:
            print(f"  WRONG  {a} vs {b}: called "
                  f"{'alternatives' if got else 'composable'}")
            bad += 1
        else:
            print(f"  ok     {a:24} and {b:22} are "
                  f"{'alternatives' if want else 'composable'}")

    read = idiom_check.resolve_all("a highly melodic patch using cv funk modules",
                                   idioms, roles)
    if len(read.alternatives) < 3:
        print(f"  WRONG  the melodic request offers only "
              f"{len(read.alternatives)} other route(s)")
        bad += 1
    else:
        print(f"  ok     the melodic request offers {len(read.alternatives)} "
              f"other routes, not one")

    group = [read.primary.slug] + read.alternatives

    # A patch that correctly realises one of the alternatives passes, where
    # today it is rejected for not being the idiom nobody asked for by name.
    other = idiom_check.synthesize(idioms["sample-and-hold-melody"], inv, roles)
    if not idiom_check.check(other, inv, idioms["sequenced-voice"], roles):
        print("  WRONG  the control is broken: a sample-and-hold melody already "
              "passes as a sequenced-voice, so this proves nothing")
        bad += 1
    else:
        built, _ = idiom_check.check_any(other, inv, group, idioms, roles)
        if built != "sample-and-hold-melody":
            print(f"  WRONG  a correct sample-and-hold melody was not accepted "
                  f"(got {built!r})")
            bad += 1
        else:
            print("  ok     a correct melody by another route is accepted as "
                  "what it is")

    # THE GATE IS NOT LOOSER. The patch the whole idiom layer exists to reject
    # -- an oscillator wired to the output and nothing else -- must fail EVERY
    # alternative, and be told what each one wanted.
    drone = {"modules": [{"id": 1, "plugin": "Fixture", "model": "audio_oscillator"},
                         {"id": 2, "plugin": "Fixture", "model": "any"}],
             "cables": [{"outputModuleId": 1, "outputId": 0,
                         "inputModuleId": 2, "inputId": 0}]}
    built, per_slug = idiom_check.check_any(drone, inv, group, idioms, roles)
    if built:
        print(f"  WRONG  a one-held-note drone was accepted as {built}")
        bad += 1
    elif len(per_slug) != len(group):
        print(f"  WRONG  only {len(per_slug)} of {len(group)} alternatives "
              f"reported what they wanted")
        bad += 1
    else:
        print(f"  ok     a one-held-note drone is rejected by all "
              f"{len(group)} routes, each naming what it wanted")

    # And every alternative offered is one a patch could actually satisfy. An
    # unbuildable alternative would be advice that wastes a retry.
    unbuildable = [s for s in group
                   if idiom_check.synthesize(idioms[s], inv, roles) is None]
    if unbuildable:
        print(f"  WRONG  offered alternatives nothing can build: {unbuildable}")
        bad += 1
    else:
        print(f"  ok     all {len(group)} offered routes are buildable")

    # The model is TOLD. Reporting them to a log and not to the contract is
    # what the failing run actually did.
    text = patch_vocabulary.for_prompt(
        "a highly melodic patch using cv funk modules", idioms)
    missing = [s for s in read.alternatives if s not in text]
    if missing:
        print(f"  WRONG  alternatives never reach the model: {missing}")
        bad += 1
    else:
        print("  ok     every alternative reaches the model, with its "
              "requirements")
    return bad


def check_explicit_acid_contract() -> int:
    """Acid is exact, its count modifier binds, and behavior cannot vanish."""
    import copy                                          # noqa: PLC0415
    import patch as patch_mod                            # noqa: PLC0415

    idioms = idiom_check.load_idioms()
    roles = idiom_check.load_roles()
    inv = idiom_check._fixture_inventory(roles)
    prompt = "a melodic acid line with accent and slide from a single sequencer"
    intent = idiom_check.resolve_intent(prompt, idioms)
    bad = 0

    read = idiom_check.resolve_all(prompt, idioms, roles)
    if intent.slug != "acid-voice" or intent.how != "named":
        print(f"  WRONG  explicit acid resolved as {intent}")
        bad += 1
    elif read.alternatives:
        print(f"  WRONG  explicit acid can be substituted by "
              f"{read.alternatives}")
        bad += 1
    elif "sequenced-voice" in read.also:
        print("  WRONG  ordinary sequenced voice is offered as a layer on top "
              "of exact acid")
        bad += 1
    else:
        print("  ok     explicit acid is one non-substitutable contract")

    # Preserve the useful broadening for the generic request that motivated
    # alternatives in the first place.
    generic = idiom_check.resolve_all(
        "a highly melodic patch using cv funk modules", idioms, roles)
    if len(generic.alternatives) < 3:
        print("  WRONG  exact acid handling removed generic melody routes")
        bad += 1
    else:
        print(f"  ok     generic melody still offers "
              f"{len(generic.alternatives)} valid routes")

    acid = idiom_check.synthesize(idioms["acid-voice"], inv, roles)
    ordinary = idiom_check.synthesize(idioms["sequenced-voice"], inv, roles)
    if acid is None or ordinary is None:
        print("  WRONG  the acid/voice control fixtures are not buildable")
        return bad + 1
    diagnosis = patch_mod.diagnose_intent(prompt, ordinary, inv, intent, idioms)
    if diagnosis.built or not diagnosis.topology:
        print("  WRONG  an ordinary sequenced voice passed explicit acid")
        bad += 1
    else:
        print("  ok     a generic sequenced voice cannot pass explicit acid")

    modifiers = idiom_check.bound_modifiers(
        prompt, idioms["acid-voice"])
    if len(modifiers) != 1 or idiom_check.check_modifiers(
            acid, inv, modifiers, roles):
        print("  WRONG  single sequencer did not bind to the valid acid patch")
        bad += 1
    else:
        two = copy.deepcopy(acid)
        sequencer = next(m for m in two["modules"]
                         if idiom_check._module_matches(
                             "sequencer", idiom_check._entry(inv, m), roles))
        duplicate = copy.deepcopy(sequencer)
        duplicate["id"] = max(m["id"] for m in two["modules"]) + 1
        two["modules"].append(duplicate)
        problems = idiom_check.check_modifiers(two, inv, modifiers, roles)
        if not problems or "found 2" not in problems[0]:
            print(f"  WRONG  two sequencers passed single: {problems}")
            bad += 1
        else:
            print("  ok     two sequencers fail the bound single modifier")

    for punctuated in ("make acid with a single sequencer, please",
                       "make acid with one-sequencer."):
        if len(idiom_check.bound_modifiers(
                punctuated, idioms["acid-voice"])) != 1:
            print(f"  WRONG  punctuation hid the hard modifier in "
                  f"{punctuated!r}")
            bad += 1
        else:
            print(f"  ok     punctuation still binds {punctuated!r}")

    # Acid intrinsically means one sequencer and three independent CV lanes;
    # these are not optional consequences of somebody saying "single".
    two = copy.deepcopy(acid)
    sequencer = next(m for m in two["modules"]
                     if idiom_check._module_matches(
                         "sequencer", idiom_check._entry(inv, m), roles))
    duplicate = copy.deepcopy(sequencer)
    duplicate["id"] = max(m["id"] for m in two["modules"]) + 1
    two["modules"].append(duplicate)
    intrinsic = idiom_check.check(two, inv, idioms["acid-voice"], roles)
    if not any("exactly 1 sequencer" in problem for problem in intrinsic):
        print(f"  WRONG  named acid accepted a second sequencer: {intrinsic}")
        bad += 1
    else:
        print("  ok     named acid rejects a second sequencer intrinsically")

    reqs = {r["id"]: r for r in idioms["acid-voice"]["topology"]}
    no_slide = idiom_check.apply_mistake(
        acid, {"do": "cut", "requirement": "slide-control",
               "_topology": idioms["acid-voice"]["topology"]}, inv, roles)
    no_slide_problems = (idiom_check.check(
        no_slide, inv, idioms["acid-voice"], roles) if no_slide else [])
    if not no_slide or reqs["slide-control"]["describe"] not in \
            no_slide_problems:
        print(f"  WRONG  acid accepted no explicit slide-control lane: "
              f"{no_slide_problems}")
        bad += 1
    else:
        print("  ok     acid rejects a missing slide-control lane")

    shared = copy.deepcopy(acid)
    seq_id = sequencer["id"]
    pitch_cable = next(c for c in shared["cables"]
                       if c["outputModuleId"] == seq_id
                       and c["inputModuleId"] == next(
                           m["id"] for m in shared["modules"]
                           if idiom_check._module_matches(
                               "slew", idiom_check._entry(inv, m), roles))
                       and c["inputId"] == 4)
    for cable in shared["cables"]:
        if cable["outputModuleId"] != seq_id:
            continue
        prole, label = idiom_check._port_info(
            inv, sequencer, "out", cable["outputId"])
        if idiom_check._port_matches("cv_out", prole, label, roles):
            cable["outputId"] = pitch_cable["outputId"]
    shared_problems = idiom_check.check(
        shared, inv, idioms["acid-voice"], roles)
    if not any("three distinct output lanes" in problem
               for problem in shared_problems):
        print(f"  WRONG  acid accepted one CV lane shared by pitch, accent, "
              f"and slide: {shared_problems}")
        bad += 1
    else:
        print("  ok     acid rejects a shared pitch/accent/slide lane")

    understood = idiom_check.reading(prompt, idioms)["known"]
    if "single" not in understood or "acid-voice" not in understood["single"]:
        print("  WRONG  the gate binds single while the request reader says "
              "nothing checks it")
        bad += 1
    else:
        print("  ok     the request reader reports single as a checked word")

    diagnosis = patch_mod.diagnose_intent(prompt, acid, inv, intent, idioms)
    if diagnosis.topology:
        print(f"  WRONG  the positive acid topology fails: "
              f"{diagnosis.topology}")
        bad += 1
    elif not diagnosis.deferred or not all("UNMEASURED" in d
                                           for d in diagnosis.deferred):
        print("  WRONG  topology-only acid is labeled full behavior success")
        bad += 1
    else:
        print(f"  ok     topology holds but {len(diagnosis.deferred)} dynamic "
              "behavior claim(s) fail closed as UNMEASURED")

    text = patch_vocabulary.for_prompt(prompt, idioms)
    if "must contain exactly one sequencer" not in text:
        print("  WRONG  the bound single-sequencer gate never reaches the model")
        bad += 1
    else:
        print("  ok     the exact modifier reaches the model contract")
    return bad


def check_knowledge() -> int:
    """The technique layer: portable, grounded, and never load-bearing.

    Three properties, and each has a way of failing silently. An entry that
    drifts into naming modules still reads perfectly. A number invented with
    confidence is indistinguishable from a measured one. And a generator that
    quietly depends on the knowledge base is fine here and broken on any
    machine that has not got it.
    """
    import copy                                          # noqa: PLC0415
    import knowledge                                     # noqa: PLC0415
    import corpus                                        # noqa: PLC0415
    idioms = idiom_check.load_idioms()
    base = knowledge.load()
    bad = 0

    # THE INCIDENT GUARD. `tools/rack/.corpus` was copied into a signed,
    # notarised app bundle by a `ditto` of the source tree -- 113 MB of other
    # people's books, uploaded to Apple. Gitignore has no authority over a file
    # copy, so the fix is that the cache does not live in the copied tree at
    # all. This is the assertion that keeps it out.
    inside = os.path.abspath(corpus.CORPUS).startswith(HERE + os.sep)
    if inside:
        print(f"  WRONG  the corpus is inside the shipped tree at "
              f"{corpus.CORPUS} — a ditto of tools/rack would put somebody "
              f"else's books inside a signed installer")
        bad += 1
    else:
        print("  ok     the corpus lives outside the tree that gets packaged")

    if knowledge.problems(base, idioms):
        print(f"  WRONG  the technique layer does not pass its own lint: "
              f"{knowledge.problems(base, idioms)[:3]}")
        bad += 1
    else:
        print(f"  ok     {len(base)} technique entries pass the lint")

    CASES = [
        ("realisation vocabulary in our own prose",
         lambda e: e["vibrato-rate"].__setitem__(
             "why", e["vibrato-rate"]["why"] + " Patch the modulator to the "
             "oscillator's frequency jack with a cable."),
         "belongs in the idiom"),
        ("a cross-reference pointing back at an idiom",
         lambda e: e["vibrato-rate"].__setitem__(
             "what", e["vibrato-rate"]["what"] + " See `krell` for the wiring."),
         "points at the idiom"),
        ("a number with no account of where it came from",
         lambda e: e["vibrato-rate"]["numbers"][0].__setitem__(
             "grounding", "well known"),
         "no account of where it came from"),
        ("a number claiming to be read with no anchor",
         lambda e: e["vibrato-rate"]["numbers"][0].pop("anchor", None) or
                   e["vibrato-rate"]["numbers"][0].__setitem__(
                       "provenance", "read"),
         "carries no anchor"),
        ("an entry that never says why the technique works",
         lambda e: e["vibrato-rate"].__setitem__("why", "because it does"),
         "does not say why it works"),
    ]
    for name, break_it, expect in CASES:
        broken = copy.deepcopy(base)
        break_it(broken)
        got = knowledge.problems(broken, idioms)
        if not any(expect in g for g in got):
            print(f"  WRONG  {name}: the lint said nothing useful: {got[:2]}")
            bad += 1
        else:
            print(f"  ok     {name}")

    # OPTIONAL MEANS OPTIONAL. With the technique layer emptied, a contract
    # still has to build and still has to carry the idiom's requirements. The
    # generator worked before this existed; it has to keep working where it
    # does not.
    real = knowledge.TECHNIQUE_DIR
    try:
        knowledge.TECHNIQUE_DIR = os.path.join(HERE, "does-not-exist")
        text = patch_vocabulary.for_prompt("a classic subtractive voice", idioms)
    finally:
        knowledge.TECHNIQUE_DIR = real
    if "subtractive-voice" not in text or "envelope has to open" not in text:
        print("  WRONG  with no knowledge base the contract lost the idiom "
              "itself")
        bad += 1
    else:
        print("  ok     the contract still builds with no knowledge base at all")

    # And with it, the numbers actually arrive. A layer nothing reads is a
    # layer that cannot help.
    got = patch_vocabulary.for_prompt("a classic subtractive voice", idioms)
    if "envelope-shape-conventions" not in got:
        print("  WRONG  the technique an idiom declares never reaches the model")
        bad += 1
    else:
        print("  ok     the technique behind an idiom reaches the model")
    return bad


def check_book_guidance_tranche() -> int:
    """The small Roads/ARP tranche is reachable, switchable and quarantined."""
    import copy                                          # noqa: PLC0415
    import source_quarantine                             # noqa: PLC0415

    idioms = idiom_check.load_idioms()
    bad = 0

    # SCREENED DUPLICATES ARE DATA, NOT A NOTE. Each disposition is bound to
    # the canonical structure it corroborates. If that structure changes, the
    # source has to be screened again rather than silently remaining a
    # "duplicate" forever.
    doc = source_quarantine.load()
    got = source_quarantine.problems(doc, idioms)
    if got:
        print(f"  WRONG  the ARP source quarantine is stale: {got[:2]}")
        bad += 1
    else:
        print(f"  ok     {len(doc['duplicates'])} ARP examples are quarantined "
              f"against canonical semantic identities")
    changed = copy.deepcopy(idioms)
    changed["subtractive-voice"]["topology"].pop()
    got = source_quarantine.problems(doc, changed)
    if not any("semantic identity no longer matches subtractive-voice" in p
               for p in got):
        print("  WRONG  changing a canonical topology did not stale its "
              "quarantined duplicate")
        bad += 1
    else:
        print("  ok     a changed canonical topology fails the quarantine")

    # THE ROADS RECORD REACHES THE GENERATOR only through the optional
    # technique layer. The always-on idiom owns topology, never sourced bounds.
    text = patch_vocabulary.for_prompt("a granular cloud", idioms)
    if "event-fusion-density" not in text or "20 events per second" not in text:
        print("  WRONG  Roads' event-fusion guidance never reaches the model")
        bad += 1
    else:
        print("  ok     Roads' event-fusion record and number reach the model")

    # MATCHED OFF/ON, WITHOUT CHECKOUT TRICKS. OFF must remove only optional
    # catalogue/technique prose. The idiom and its topology remain byte-for-
    # byte sourced from the same library, so the control still builds the same
    # requested kind of patch.
    old = os.environ.get(patch_vocabulary.BOOK_GUIDANCE_ENV)
    try:
        os.environ[patch_vocabulary.BOOK_GUIDANCE_ENV] = "off"
        off = patch_vocabulary.for_prompt("a granular cloud", idioms)
        os.environ[patch_vocabulary.BOOK_GUIDANCE_ENV] = "on"
        on = patch_vocabulary.for_prompt("a granular cloud", idioms)
    finally:
        if old is None:
            os.environ.pop(patch_vocabulary.BOOK_GUIDANCE_ENV, None)
        else:
            os.environ[patch_vocabulary.BOOK_GUIDANCE_ENV] = old
    topology = "a fast envelope has to window the source into grains"
    if topology not in off or topology not in on:
        print("  WRONG  the book-guidance switch changed the idiom topology")
        bad += 1
    elif ("event-fusion-density" in off or "20 events per second" in off or
          "event-fusion-density" not in on or "20 events per second" not in on):
        print("  WRONG  FORGE_BOOK_GUIDANCE does not isolate the book layer")
        bad += 1
    else:
        print("  ok     FORGE_BOOK_GUIDANCE=off/on isolates optional guidance")
    return bad


def check_named_sounds() -> int:
    """A request that names a sound gets that sound's settings. By measurement.

    THIS IS THE TEST THAT WAS MISSING. The catalogue of named sounds was
    extracted, verified and anchored, and reached nothing: it is keyed by
    instrument name, the only lookup that existed took an idiom slug, and the
    two never met. Nothing failed. `knowledge` was imported, `render_for` was
    called, the code path existed and returned an empty string, and "make me a
    cello" produced a contract of zero characters while `cello` sat in the
    file.

    So none of this asserts that a function is called. It asserts that the
    NUMBERS arrive in the text the model receives, and that they do not arrive
    for a request that did not ask for them.
    """
    import knowledge                                     # noqa: PLC0415
    idioms = idiom_check.load_idioms()
    entries = knowledge.load()
    bad = 0

    core_alias = {
        "core": {"id": "core", "kind": "settings", "family": "effects",
                 "names": ["core"], "what": "wrong", "why": "wrong"}}
    if knowledge.for_prompt(
            "use Core/AudioInterface2 as the output", core_alias):
        print("  WRONG  a qualified Core module name became a sound recipe")
        bad += 1
    else:
        print("  ok     qualified module identities never become sound recipes")

    def contract_for(prompt: str) -> str:
        """EXACTLY the block patch.py substitutes, branch and all.

        The first version of this test called `patch_vocabulary.for_prompt`
        directly and passed while the feature did nothing. patch.py chooses
        between two blocks, and a request that names a SOUND resolves to no
        idiom -- so it takes the OTHER branch, the one the catalogue lookup was
        not in. Testing the function proved the function worked. Nobody had
        tested the path.
        """
        claimed = idiom_check.resolve_intent(prompt, idioms)
        return (patch_vocabulary.for_prompt(prompt, idioms) if claimed.slug
                else patch_vocabulary.render(idioms, prompt))

    settings = {e["id"]: e for e in entries.values()
                if e.get("kind") == "settings"}
    if len(settings) < 40:
        print(f"  WRONG  only {len(settings)} settings records loaded")
        bad += 1
    else:
        print(f"  ok     {len(settings)} named sounds are loaded")

    # FIRES. A named instrument reaches the model with its values.
    for prompt, want in [("make me a cello", "cello"),
                         ("a warm trumpet sound", "trumpet"),
                         ("something like a bell", "bell")]:
        got = knowledge.for_prompt(prompt, entries)
        text = contract_for(prompt)
        hit = [e for e in got if want in e["names"]]
        if not hit:
            print(f"  WRONG  {prompt!r} matched {[e['id'] for e in got]}, "
                  f"not {want}")
            bad += 1
            continue
        # The values, in the contract, not merely in the match.
        nums = [n["value"] for n in hit[0].get("numbers") or []]
        missing = [v for v in nums if v.split(",")[0] not in text]
        if want not in text.lower():
            missing.append(f"the name {want!r} itself")
        if not nums:
            print(f"  WRONG  the {want} record carries no values")
            bad += 1
        elif missing:
            print(f"  WRONG  {want}'s values never reach the contract: "
                  f"{missing}")
            bad += 1
        else:
            print(f"  ok     {prompt!r} puts {len(nums)} measured value(s) in "
                  f"front of the model")

        # Guidance means the requested recipe is the answer, not one row in a
        # glossary. Keep this coupled to contract_for(): the first catalogue
        # regression passed by testing a helper that production never called.
        target = text.find("## the sound this request names")
        if target != 0:
            print(f"  WRONG  {prompt!r} does not lead with its matched recipe")
            bad += 1
        elif "## named sounds" in text or "## other named sounds" in text:
            print(f"  WRONG  {prompt!r} still receives the unrelated recipe "
                  "glossary")
            bad += 1
        else:
            print(f"  ok     {prompt!r} leads with one target, not the whole "
                  "catalogue")

    # A FAMILY LANDS SOMEWHERE SENSIBLE when nothing is named outright.
    # Either route is right: a record whose own name carries the word, or the
    # family fallback. The assertion is about where it LANDS, not which
    # mechanism got it there -- the first version of this demanded the family
    # route and failed when the better answer appeared, because "Brass Section"
    # matches "a brass stab" by name and is a more sensible reply than three
    # alphabetically-first members of the brass family.
    got = knowledge.for_prompt("a brass stab", entries)
    astray = [e["id"] for e in got
              if e.get("family") != "brass" and "brass" not in " ".join(e["names"])]
    if not got or astray:
        print(f"  WRONG  'a brass stab' gave {[e['id'] for e in got]}, "
              f"astray: {astray}")
        bad += 1
    else:
        print(f"  ok     an unlisted request lands on {len(got)} sensible "
              f"record(s): {', '.join(e['names'][0] for e in got)}")

    # DOES NOT FIRE ON EVERYTHING. A recipe surfaced for a sound nobody asked
    # for is worse than none: it pushes the patch toward the wrong settings,
    # confidently. "a subtractive voice" is architecture, not a choir.
    for prompt in ["a classic subtractive voice", "just make some interesting sounds",
                   "a krell patch that plays itself", "an evolving ambient drone",
                   "four different speeds coming from one clock"]:
        got = knowledge.for_prompt(prompt, entries)
        if got:
            print(f"  WRONG  {prompt!r} summoned {[e['id'] for e in got]}")
            bad += 1
    if not bad:
        print("  ok     five requests that name no sound summon no settings")

    # And every name is one the catalogue's own contents page agrees with --
    # the grid headings are the worst-OCR'd lines in the book, and a garbled
    # name reaching the model is a sound nobody can ask for.
    import re                                            # noqa: PLC0415
    odd = [e["names"][0] for e in settings.values()
           if not re.fullmatch(r"[a-z0-9'&()./ -]+", e["names"][0])]
    if odd:
        print(f"  WRONG  names that never got cleaned: {odd[:5]}")
        bad += 1
    else:
        print("  ok     every name survived a second, independent reading")
    return bad


def check_notice() -> int:
    """The published page says what the data says, and quotes nobody.

    Three ways an acknowledgements page goes wrong, all of them quiet: it
    drifts from the library it describes, it lists a work under "derived from"
    that nothing verified, or it reproduces the source text it is thanking
    somebody for.
    """
    import notice                                        # noqa: PLC0415
    idioms = idiom_check.load_idioms()
    bad = 0

    if notice.main(["notice.py", "--check"]) != 0:
        print("  WRONG  SOURCES.md has drifted from the library")
        bad += 1
    else:
        print("  ok     SOURCES.md matches the library")

    page = notice.render(idioms)

    # No source text. The anchors exist so a citation can be falsified against
    # a local corpus, and every one of them is somebody else's copyrighted
    # prose; an acknowledgements page that reproduced them would be the one
    # place this library republished what it promised not to.
    # Only idioms that HAVE a quote can leak one. Testing them all made the
    # needle an empty string for every canon record, and `"" in page` is true,
    # so the check reported all 83 of them and could never have reported
    # anything else.
    quotes = {i["slug"]: (i.get("anchor") or {}).get("quote", "")
              for i in idioms.values()}
    quotes = {s: q for s, q in quotes.items() if len(q) >= 24}
    leaked = [s for s, q in quotes.items() if q[:40] in page]
    if not quotes:
        print("  WRONG  no anchored idiom to test the leak check against")
        bad += 1
    elif leaked:
        print(f"  WRONG  the notice reproduces source text from {leaked}")
        bad += 1
    else:
        print(f"  ok     the notice quotes none of the {len(quotes)} passages "
              f"it cites")

    # And the leak check can see a leak. A page with one quote pasted into it
    # must be caught, or the clean result above means nothing.
    planted = page + "\n" + next(iter(quotes.values()))
    if not [s for s, q in quotes.items() if q[:40] in planted]:
        print("  WRONG  a notice with source text pasted into it passed the "
              "leak check")
        bad += 1
    else:
        print("  ok     a notice with source text in it is caught")

    # Only verified citations may appear under "derived from". The control is
    # a library where the one `read` record fails its anchor: it must move.
    import copy                                          # noqa: PLC0415
    faked = copy.deepcopy(idioms)
    for slug, idiom in faked.items():
        idiom["provenance"] = "canon"
        idiom.pop("anchor", None)
    faked_page = notice.render(faked)
    derived = faked_page.split("## Derived from")[1].split("##")[0]
    if "nothing yet" not in derived:
        print("  WRONG  a library with no verified citation still lists works "
              "as derived from")
        bad += 1
    else:
        print("  ok     with nothing verified, 'derived from' is empty")

    # And the counts are counted, not written. If they were prose they would
    # be the first thing to go stale, and the most trusted.
    n = len(idioms)
    if f"**{n}** idioms" not in page:
        print(f"  WRONG  the notice does not state the real total ({n})")
        bad += 1
    else:
        read = sum(1 for i in idioms.values() if i.get("provenance") == "read")
        print(f"  ok     the notice publishes its own ratio ({read} of {n})")
    return bad


def filtered_snare_cases(idioms: dict) -> int:
    names = {"Noise": ["Noise"], "VCF": ["Filter"], "VCA": ["Amplifier"],
             "ADSR": ["Envelope generator"], "SEQ3": ["Sequencer"]}
    modules = {name: {"tags": tags} for name, tags in names.items()}
    modules["SEQ3"].update(outputs=["Trigger", "CV 1"], roles_out=["Trigger", "Cv"])
    modules["ADSR"].update(inputs=["Attack", "Decay", "Sustain", "Release", "Gate"])
    modules["Noise"].update(outputs=["White noise"])
    modules["VCA"].update(inputs=["Exp CV", "Lin CV", "Channel 1"], roles_in=["Cv", "Cv", "Audio"])
    inv = {"Fundamental": {"version": "2.6.4", "modules": modules},
           "ForgeModular": {"modules": {"CLOCKWEAVE": {
               "tags": ["Clock generator"], "outputs": ["Clock"], "roles_out": ["Clock"]}}}}
    graph = {"modules": [
        {"id": index, "plugin": "Fundamental", "model": model}
        for index, model in enumerate(names, start=10)
    ] + [{"id": 15, "plugin": "ForgeModular", "model": "CLOCKWEAVE"}],
        "cables": [dict(outputModuleId=a, outputId=b, inputModuleId=c, inputId=d)
                   for a, b, c, d in [(10, 0, 11, 3), (11, 0, 12, 2), (13, 0, 12, 0),
                                      (14, 1, 13, 4), (15, 0, 14, 1)]]}
    params = [{"id": 3, "value": 8}] + [
        {"id": 4 + step, "value": 10 if step in (2, 6) else 0}
        for step in range(8)]
    graph["modules"][4]["params"] = params
    idiom = idioms["snare-drum"]
    problems = idiom_check.check(graph, inv, idiom)
    if problems:
        print(f"  WRONG  filtered sequencer snare rejected: {problems}")
        return 1
    bad = 0
    for cut in range(len(graph["cables"])):
        candidate = copy.deepcopy(graph)
        candidate["cables"].pop(cut)
        if not idiom_check.check(candidate, inv, idiom):
            print(f"  WRONG  broken filtered snare admitted after cutting cable {cut}")
            bad += 1
    candidate = copy.deepcopy(graph)
    candidate["modules"][4]["params"][4]["value"] = 10
    if not idiom_check.check(candidate, inv, idiom):
        print("  WRONG  adjacent SEQ3 high steps counted as separate drum triggers")
        bad += 1
    return bad


def main() -> int:
    if "--capture-vendor" in sys.argv:
        return capture_vendor()
    bad = 0

    print("idioms can fail:")
    if idiom_check.self_test(verbose=False) != 0:
        bad += 1

    print("\nprompts reach the right idiom:")
    idioms = idiom_check.load_idioms()
    bad += filtered_snare_cases(idioms)
    named = implied = 0
    for prompt, want in RESOLUTIONS:
        got = idiom_check.resolve_exact(prompt, idioms)
        if got == want:
            print(f"  ok     {want or '(none)':<18} <- {prompt[:48]}")
            if want:
                named += 1 if any(
                    n.lower() in prompt.lower()
                    for n in idioms[want].get("names", [])) else 0
                implied += 0 if any(
                    n.lower() in prompt.lower()
                    for n in idioms[want].get("names", [])) else 1
        else:
            print(f"  WRONG  wanted {want!r}, got {got!r} <- {prompt}")
            bad += 1
    # The "implying" half is the one that would silently go untested if every
    # prompt were written by someone who already knew the vocabulary.
    if implied < 3:
        print(f"  WRONG  only {implied} prompt(s) imply an idiom without naming "
              f"it — the implied half is barely tested")
        bad += 1
    else:
        print(f"  ok     {named} named, {implied} implied")

    print("\nthe library's own lint can fail:")
    bad += check_library_lint()

    print("\ncitations can be caught:")
    bad += check_provenance()

    print("\nnothing is named after a source:")
    bad += check_filenames()

    print("\na request with more than one right answer:")
    bad += check_multi_idiom()

    print("\nan explicitly named acid request stays exact:")
    bad += check_explicit_acid_contract()

    print("\nthe knowledge base is portable and optional:")
    bad += check_knowledge()

    print("\nthe Roads/ARP experiment tranche is bounded and switchable:")
    bad += check_book_guidance_tranche()

    print("\na request that names a sound gets its settings:")
    bad += check_named_sounds()

    print("\nthe notice tells the truth:")
    bad += check_notice()

    print("\nfragments compose:")
    bad += check_fragments()

    print("\nthe modules everyone actually has:")
    bad += check_vendor(idioms)

    print("\nthe melodic case, on modules that really exist:")
    bad += check_sequenced_voice(idioms)
    bad += check_role_fixes()
    bad += check_fundamental_vco2_wavetable_role()
    bad += check_shelves_output_roles()
    bad += check_unknown_ports(idioms)
    bad += check_vendor_freshness()

    print("\nreal patches are told apart:")
    bad += check_corpus(idioms)

    print("\nthe vocabulary reaches the model:")
    marker_only = "build a patch\n" + patch_vocabulary.MARKER + "\ngo"
    if not patch_vocabulary.guard(marker_only):
        print("  WRONG  an unsubstituted contract passed the guard")
        bad += 1
    else:
        print("  ok     an unsubstituted contract is rejected")

    if not patch_vocabulary.guard("a contract with no idioms in it"):
        print("  WRONG  an empty vocabulary passed the guard")
        bad += 1
    else:
        print("  ok     an empty vocabulary is rejected")

    # The rule the model kept breaking, and had never been told. The lint
    # caught it after the fact, which costs a retry every time and teaches the
    # model nothing -- five of the idioms in this library were themselves
    # written in violation of it before the fixture started enforcing it.
    with open(os.path.join(HERE, "prompt", "patch_contract.md"),
              encoding="utf-8") as source:
        contract = source.read()
    if "takes exactly ONE cable" not in contract:
        print("  WRONG  the contract never states that an input takes one cable")
        bad += 1
    elif "mixer" not in contract.lower():
        print("  WRONG  the contract states the rule without the remedy")
        bad += 1
    else:
        print("  ok     the one-cable-per-input rule is stated, with the remedy")

    if "Every identity/index field is a JSON integer" not in contract:
        print("  WRONG  the model is not told Rack identities require JSON integers")
        bad += 1
    else:
        print("  ok     exact Rack JSON integer identity types reach the model")

    assembled = "prompt\n" + patch_vocabulary.render() + "\nend"
    problems = patch_vocabulary.guard(assembled)
    if problems:
        print(f"  WRONG  a good contract was rejected: {problems}")
        bad += 1
    else:
        print("  ok     a properly assembled contract passes")

    # Every idiom has to be renderable, or it teaches nothing however well it
    # checks. Cheap, and catches a record that parses but says nothing.
    thin = [s for s, i in idioms.items()
            if len(i.get("is", "")) < 40 or not i.get("sounds_right_when")]
    if thin:
        print(f"  WRONG  idioms with nothing to teach: {thin}")
        bad += 1
    else:
        print(f"  ok     all {len(idioms)} idioms describe themselves")

    # A requirement must be satisfiable by the modules the contract asks for.
    #
    # The fixture that certifies these idioms builds its patch from the
    # TOPOLOGY, inventing a module for whatever role a requirement names. The
    # model gets `at_least`. So an idiom could require a cable to a module the
    # contract never asked for, and the self-test would still prove it
    # satisfiable -- the instrument knowing more than the thing it tested.
    # Forty-seven requirements were in that state.
    #
    # needed_modules() now derives the list from both, so the contract cannot
    # omit a role its own requirements use. This checks that it does not.
    missing = []
    for slug, idiom in sorted(idioms.items()):
        listed = set(patch_vocabulary.needed_modules(idiom))
        for req in idiom.get("topology") or []:
            for key in ("from_module", "to_module"):
                role = req.get(key)
                if role and role != "any" and role not in listed:
                    missing.append(f"{slug}/{req.get('id')} needs {role}")
    if missing:
        print(f"  WRONG  requirements naming a module the contract never asks "
              f"for: {missing[:6]}")
        bad += 1
    else:
        print("  ok     every requirement's modules are in the contract")

    # And a gate has to come from somewhere. A requirement can say "from any
    # module" -- which is unsatisfiable when nothing in the patch emits a
    # gate at all. The kick drum was exactly that: told "something has to
    # trigger it" and never told to include something that could, so it was
    # the one prompt of twelve that never built.
    GATE_SOURCES = {"clock", "sequencer", "clock_modulator", "logic",
                    "random", "function_generator", "lfo"}
    ungated = []
    for slug, idiom in sorted(idioms.items()):
        listed = set(patch_vocabulary.needed_modules(idiom))
        for req in idiom.get("topology") or []:
            if req.get("from_module") not in (None, "any"):
                continue
            if req.get("from_port") not in ("gate_out", "clock_out"):
                continue
            if not (listed & GATE_SOURCES):
                ungated.append(f"{slug}/{req.get('id')}")
    if ungated:
        print(f"  WRONG  requires a gate no listed module can emit: {ungated}")
        bad += 1
    else:
        print("  ok     every gate requirement has a module that can emit one")

    # Relaying through a multiple keeps the signal's KIND, and only its kind.
    #
    # Two bugs met here. The widening asked the MULT's own jack to look like a
    # gate -- a mult's outputs are "1 2 3", role Cv, whatever is fed in -- so a
    # kick clocked through one was told nothing triggered it. Exempting the
    # relayed jack then let ANY signal through a multiple satisfy any
    # requirement, so the kind is checked where it is actually settled: the
    # cable entering the chain.
    #
    # And the exemption was dead code at first. It marked "modules added by
    # widening", but when from_module is "any" every module is a candidate
    # already, so nothing was ever added -- which is exactly the requirement
    # that needs it. Both cases are here because only having the positive one
    # would pass with the check removed.
    mods = [{"id": 1, "plugin": "ForgeModular", "model": "LFO"},
            {"id": 2, "plugin": "ForgeModular", "model": "MULT"},
            {"id": 3, "plugin": "ForgeModular", "model": "DUALAD"},
            {"id": 4, "plugin": "ForgeModular", "model": "VCO"},
            {"id": 5, "plugin": "ForgeModular", "model": "VCA"},
            {"id": 6, "plugin": "Core", "model": "AudioInterface2"}]
    rest = [{"outputModuleId": 3, "outputId": 1, "inputModuleId": 4, "inputId": 0},
            {"outputModuleId": 3, "outputId": 3, "inputModuleId": 5, "inputId": 0},
            {"outputModuleId": 4, "outputId": 3, "inputModuleId": 5, "inputId": 1},
            {"outputModuleId": 5, "outputId": 0, "inputModuleId": 6, "inputId": 0}]

    def through_mult(out_port):
        return {"modules": mods,
                "cables": [{"outputModuleId": 1, "outputId": out_port,
                            "inputModuleId": 2, "inputId": 0},
                           {"outputModuleId": 2, "outputId": 0,
                            "inputModuleId": 3, "inputId": 0}] + rest}

    import patch as patch_mod
    live_inv = patch_mod.inventory()

    def triggered(patch):
        return [p for p in idiom_check.check(patch, live_inv,
                                             idioms["kick-drum"])
                if "trigger" in p]

    # An oscillator's PULSE carries the same label as an LFO's square and is
    # not a clock. Widening gate_out to accept SQR/PLS made a VCO retriggering
    # an envelope at audio rate read as "something triggers it", because the
    # label fallback overruled a role that was present and said Audio.
    def from_source(model, out_port):
        m = [{"id": 1, "plugin": "ForgeModular", "model": model}] + mods[2:]
        return {"modules": m,
                "cables": [{"outputModuleId": 1, "outputId": out_port,
                            "inputModuleId": 3, "inputId": 0}] + rest}

    if triggered(from_source("LFO", 1)):
        print("  WRONG  an LFO's square is not accepted as a trigger")
        bad += 1
    else:
        print("  ok     an LFO's square fires an envelope")
    if triggered(from_source("VCO", 1)):
        print("  ok     an oscillator's pulse does not count as a clock")
    else:
        print("  WRONG  a VCO's audio-rate PULSE satisfied a gate requirement "
              "— a label must not overrule a role that says Audio")
        bad += 1

    # LFO out1 is SQR, a gate. out0 is TRI, which is not.
    if triggered(through_mult(1)):
        print("  WRONG  a gate relayed through a multiple is not accepted — "
              "the ordinary way to fire two envelopes from one clock")
        bad += 1
    else:
        print("  ok     a gate relayed through a multiple counts as a trigger")
    if triggered(through_mult(0)):
        print("  ok     a non-gate through the same multiple does not")
    else:
        print("  WRONG  a triangle wave through a multiple satisfied a GATE "
              "requirement — the relay exemption is unconditional")
        bad += 1

    print("\nFAILED" if bad else "\nall good")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
