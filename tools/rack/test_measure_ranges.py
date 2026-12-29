#!/usr/bin/env python3
"""Does the range-measuring harness place its scanner where it can see?

    python3 tools/rack/test_measure_ranges.py

Everything this harness has got wrong produced the same symptom -- a clean run
reporting that nothing was measured -- and none of it announced itself:

  * The scanner listed FIRST. CARTOG scans the rack it finds when it is added,
    and Rack adds modules in the order the patch names them, so a scanner in
    front of its subjects measures an empty rack. Verified against Rack: first,
    it logs "CARTOG placed alongside 1 modules"; last, alongside all of them.

  * The port map's `modules` read as a dict. It is a LIST of entries carrying
    their own plugin/model, so `.get(slug)` returns nothing for every module of
    every plugin -- indistinguishable from a scan that found none.

  * Rack launched from a shell with no GUI login session. It aborts inside
    CoreMIDI long before it reaches the patch, so the map simply does not
    change and the run looks like an empty library.

  * Rack launched with our stdin. It prints "Press enter to exit." and waits on
    that terminal forever, leaving a live Rack holding an audio device for
    somebody else to find and force-quit.

All four are invisible in code that has no output of its own to check, which is
why they are tested here rather than trusted to the next full run: a full run
needs Rack, a machine, an audio device and a minute, and it reports the same
zero for a broken instrument as for an empty library.
"""

from contextlib import redirect_stderr
import io
import json
import os
import sys
import tempfile
from unittest.mock import Mock, call, patch

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import measure_ranges as mr                                 # noqa: E402


def check(ok: bool, label: str, detail: str = "") -> int:
    print(f"  {'ok    ' if ok else 'WRONG '} {label}"
          + (f" — {detail}" if detail and not ok else ""))
    return 0 if ok else 1


def test_scanner_is_last() -> int:
    """The scanner has to be the last module the patch names."""
    bad = 0
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "p.vcv")
        models = ["Steps", "Ouros", "Node"]
        n = mr.write_patch(path, "CVfunk", models)
        with open(path) as f:
            patch = json.load(f)
        mods = patch["modules"]

        bad += check(n == len(mods) == len(models) + 1,
                     "the patch holds every subject and the scanner",
                     f"wrote {len(mods)} for {len(models)} subjects")

        scanners = [i for i, m in enumerate(mods)
                    if m.get("model") == mr.SCANNER["model"]]
        bad += check(len(scanners) == 1, "exactly one scanner",
                     f"found {len(scanners)}")
        bad += check(scanners == [len(mods) - 1],
                     "the scanner is LAST, so every subject is already placed "
                     "when it scans",
                     f"it sits at index {scanners} of {len(mods)}")

        subjects = [m["model"] for m in mods
                    if m.get("plugin") == "CVfunk"]
        bad += check(subjects == models, "every subject is named, in order",
                     f"got {subjects}")

        ids = [m["id"] for m in mods]
        bad += check(len(set(ids)) == len(ids), "no two modules share an id",
                     f"got {ids}")

        positions = [tuple(m["pos"]) for m in mods]
        bad += check(len(set(positions)) == len(positions),
                     "no two modules are placed in one slot",
                     f"got {positions}")
    return bad


def test_explicit_model_selectors_are_pack_bound() -> int:
    """Qualified selectors normalize only when their pack matches the command."""
    available = ["Steps", "Ouros"]
    bad = 0
    bad += check(
        mr.validate_requested_models(
            "CVfunk", ["CVfunk/Steps", "Ouros"], available) ==
        ["Steps", "Ouros"],
        "qualified and bare selectors normalize against one installed pack")
    try:
        mr.validate_requested_models(
            "CVfunk", ["CVfunk/Steps", "Fundamental/VCO"], available)
    except ValueError as exc:
        bad += check("mixed-pack" in str(exc),
                     "a selector from another pack is rejected",
                     str(exc))
    else:
        bad += check(False, "a selector from another pack is rejected")
    try:
        mr.validate_requested_models("CVfunk", ["Missing"], available)
    except ValueError as exc:
        bad += check("installed manifest" in str(exc),
                     "an unknown model is rejected before Rack",
                     str(exc))
    else:
        bad += check(False, "an unknown model is rejected before Rack")
    return bad


def test_invalid_explicit_selection_never_checks_or_launches_rack() -> int:
    """A malformed pack invocation fails before Rack discovery or launch."""
    stderr = io.StringIO()
    with (patch.object(mr, "installed_modules", return_value=["VCO"]),
          patch.object(mr, "rack_binary",
                       side_effect=AssertionError("Rack discovery happened")),
          redirect_stderr(stderr)):
        code = mr.main(["measure_ranges.py", "ImpromptuModular",
                        "ImpromptuModular/AudibleInstruments", "Fundamental/VCO"])
    bad = check(
        code == 2 and "mixed-pack module 'Fundamental/VCO'" in stderr.getvalue(),
        "mixed-pack invocation is rejected before Rack discovery",
        stderr.getvalue())
    for args, reason in (
            (["Fundamental", "VCO", "Fundamental/VCO"], "duplicate"),
            (["Fundamental", "Fundamental/VCO/1"], "malformed"),
            (["ImpromptuModular", "AudibleInstruments"], "installed manifest"),
            (["Fundamental/VCO"], "pack name"),
            (["--all", "VCO"], "--all"),
            (["Uninstalled"], "installed manifest")):
        stderr = io.StringIO()
        with (patch.object(mr, "installed_modules",
                           side_effect=lambda pack: ["VCO"] if pack == "Fundamental" else []),
              patch.object(mr, "rack_binary") as discover,
              patch.object(mr, "measure_batch") as scan,
              redirect_stderr(stderr)):
            discover.return_value = None
            code = mr.main(["measure_ranges.py", *args])
        bad += check(code == 2 and reason in stderr.getvalue()
                     and not discover.called and not scan.called,
                     f"{args} rejected without Rack", stderr.getvalue())
    return bad


def test_portmap_is_a_list() -> int:
    """`modules` is a list of entries, and reading it as one finds the ranges."""
    portmap = {"modules": [
        {"plugin": "CVfunk", "model": "Steps", "params": [
            {"index": 0, "name": "Bias", "minValue": -5.0, "maxValue": 5.0,
             "defaultValue": 1.0},
            {"index": 1, "name": "Step", "minValue": 0.0, "maxValue": 1.0}]},
        {"plugin": "CVfunk", "model": "Ouros", "params": [
            {"index": 0, "name": "Rate"}]},          # measured, but no ranges
        {"plugin": "CVfunk", "model": "CVfunkBlank", "params": []},
        {"plugin": "Fundamental", "model": "VCO", "params": [
            {"index": 0, "name": "Freq", "minValue": -4.0, "maxValue": 4.0}]},
    ]}
    bad = 0
    seen = mr.ranges_by_model(portmap, "CVfunk")
    bad += check(set(seen) == {"Steps", "Ouros", "CVfunkBlank"},
                 "every entry of the plugin is found", f"found {sorted(seen)}")
    bad += check(seen.get("Steps") == (2, 2), "a measured module's ranges count",
                 f"got {seen.get('Steps')}")
    bad += check(mr.measured(portmap, "CVfunk") == (2, 1),
                 "modules with params, and those carrying ranges",
                 f"got {mr.measured(portmap, 'CVfunk')}")
    bad += check(mr.measured(portmap, "Fundamental") == (1, 1),
                 "one plugin's entries are not read as another's",
                 f"got {mr.measured(portmap, 'Fundamental')}")

    # A dict-shaped read returns nothing and looks like an empty library, so
    # the empty answer has to be reserved for a plugin that really has none.
    bad += check(mr.measured(portmap, "Bogaudio") == (0, 0),
                 "a plugin with no entries reads as none")
    return bad


def test_shortfall_names_what_is_missing() -> int:
    """A run's verdict is which models still lack ranges, not a total."""
    portmap = {"modules": [
        {"plugin": "CVfunk", "model": "Steps", "params": [
            {"index": 0, "name": "Bias", "minValue": -5.0, "maxValue": 5.0}]},
        {"plugin": "CVfunk", "model": "Ouros", "params": [
            {"index": 0, "name": "Rate"}]},
        {"plugin": "CVfunk", "model": "CVfunkBlank", "params": []},
    ]}
    bad = 0
    missing, unranged = mr.shortfall(
        portmap, "CVfunk", ["Steps", "Ouros", "CVfunkBlank", "Node"])
    bad += check(missing == ["Node"], "a model never mapped is named",
                 f"got {missing}")
    bad += check(unranged == ["Ouros"],
                 "a model mapped WITHOUT ranges is named", f"got {unranged}")
    # A blank panel has nothing to measure, and counting it against the run
    # would make a correct scan report a failure it cannot fix.
    bad += check("CVfunkBlank" not in missing + unranged,
                 "a module with no params is not held against the run")
    return bad


def test_a_module_left_by_an_older_scanner_is_named() -> int:
    """A sweep can finish looking complete with subjects an abort never touched.

    The entry is present and it parses; it is simply less than the scanner
    that wrote the rest of the map would have recorded. Nothing else in the
    run notices, which is exactly why a partial sweep reads as a finished one.
    """
    portmap = {"modules": [
        {"plugin": "CVfunk", "model": "Steps", "scan": 4, "params": [
            {"index": 0, "name": "Bias", "minValue": -5.0, "maxValue": 5.0}]},
        {"plugin": "CVfunk", "model": "Ouros", "scan": 3, "params": [
            {"index": 0, "name": "Rate", "minValue": 0.0, "maxValue": 1.0}]},
        {"plugin": "Fundamental", "model": "VCO", "scan": 4, "params": []},
    ]}
    bad = 0
    models = ["Steps", "Ouros", "Node"]
    bad += check(mr.stale_scans(portmap, "CVfunk", models) == ["Ouros"],
                 "a subject an abort skipped is named, even carrying ranges",
                 f"got {mr.stale_scans(portmap, 'CVfunk', models)}")
    # The bar is the map's own newest version, so bumping CARTOG's scan
    # version cannot leave this check quietly comparing against a stale one.
    older = {"modules": [dict(e, scan=3) for e in portmap["modules"]]}
    bad += check(mr.stale_scans(older, "CVfunk", models) == [],
                 "a map written entirely by one scanner has nothing stale in it",
                 f"got {mr.stale_scans(older, 'CVfunk', models)}")
    bad += check(mr.stale_scans({"modules": []}, "CVfunk", models) == [],
                 "an empty map reports nothing rather than everything")
    return bad


def test_scan_is_read_from_racks_own_log() -> int:
    """How many modules the scanner saw, so a zero can be told from a misfire."""
    bad = 0
    bad += check(mr.scanned_alongside(
        "[0.6 info CARTOG.cpp:588 onAdd] forge: CARTOG placed alongside 44 "
        "modules; scanning") == 44, "the count is read back", "")
    # Two scans in one session: the last one is the rack as it ended up.
    bad += check(mr.scanned_alongside(
        "forge: CARTOG placed alongside 1 modules; scanning\n"
        "forge: CARTOG placed alongside 44 modules; scanning") == 44,
        "the last scan of a session wins")
    bad += check(mr.scanned_alongside("Loading patch /tmp/x.vcv") is None,
                 "a log with no scan in it reports no scan, not zero")
    return bad


def test_the_launch_is_a_plain_exec() -> int:
    """Rack is launched directly, and NOT through `launchctl asuser`.

    Wrapping it looks right -- CoreMIDI wants the user's GUI bootstrap
    namespace -- and is measurably wrong: `launchctl asuser` needs root, and
    without it the command is never executed at all. Over SSH, 50 of 50
    wrapped probes failed where 0 of 50 unwrapped ones did. This guards the
    plain exec against being helpfully re-wrapped.
    """
    bad = 0
    argv = mr.rack_argv("/A/Rack", "/scratch", "/p.vcv")
    bad += check(argv == ["/A/Rack", "-h", "-u", "/scratch", "/p.vcv"],
                 "the launch is a plain exec of the Rack binary", f"got {argv}")
    bad += check("launchctl" not in argv,
                 "and is not wrapped in launchctl, which would need root")
    return bad


def test_the_crash_report_outranks_the_scraped_log() -> int:
    """A macOS crash report decides the verdict where one exists.

    Rack's own log carries the stack only when its signal handler got to run;
    the crash report is written either way. And an unrecognised crash must
    stay fatal on the first one -- it might be ours, and retrying something
    that might be ours is how a real defect gets papered over.
    """
    class FakeCrash:
        def __init__(self, retryable, summary):
            self.retryable, self.summary = retryable, summary

    bad = 0
    coremidi = [FakeCrash(True, "aborted in CoreMIDI driver init")]
    unknown = [FakeCrash(False, "removeModule_NoLock assert")]

    bad += check(mr.exit_verdict("", coremidi) ==
                 "Rack aborted in CoreMIDI before it reached the patch",
                 "a retryable crash is reported as the CoreMIDI abort",
                 f"got {mr.exit_verdict('', coremidi)!r}")
    bad += check("removeModule_NoLock assert" in mr.exit_verdict("", unknown),
                 "an unrecognised crash is reported with its own summary",
                 f"got {mr.exit_verdict('', unknown)!r}")
    # The log said nothing; the report is what supplied the verdict in both.
    bad += check(mr.exit_verdict("") == "Rack exited before it scanned",
                 "and with no report at all, the log is the fallback",
                 f"got {mr.exit_verdict('')!r}")
    return bad


def test_a_coremidi_abort_is_recognised_by_its_stack() -> int:
    """The abort is claimed on Rack's own frames, not on "the launch failed".

    Two confident diagnoses of this abort have already been wrong -- a missing
    GUI session, and client exhaustion from relaunching in a loop -- so what
    is left says only what the stack shows, and says it only when the stack
    shows it.
    """
    bad = 0
    crash = ("main + 2912\n  rack::rtmidiInit()\n"
             "    MidiInCore::getCoreMidiClientSingleton(...)\nabort()")
    bad += check(mr.aborted_in_coremidi(crash),
                 "Rack's MIDI-init stack is recognised")
    bad += check(mr.exit_verdict(crash) ==
                 "Rack aborted in CoreMIDI before it reached the patch",
                 "and reported as what was seen, blaming nothing else",
                 f"got {mr.exit_verdict(crash)!r}")

    # An unrelated death must NOT be claimed for this mechanism, or the
    # diagnosis stops meaning anything the moment it is right.
    other = "[0.6] Loading patch /tmp/x.vcv\nSegmentation fault"
    bad += check(not mr.aborted_in_coremidi(other),
                 "an unrelated death is not claimed for CoreMIDI")
    bad += check(mr.exit_verdict(other) == "Rack exited before it scanned",
                 "and is reported plainly", f"got {mr.exit_verdict(other)!r}")
    return bad


def test_launch_closes_stdin() -> int:
    """Rack is launched with no stdin, or it waits on ours forever.

    Headless Rack prints "Press enter to exit." and blocks on whatever
    terminal it inherited. Every run then leaves a live Rack holding an audio
    device until somebody force-quits it, which is a cost paid by whoever is
    at the machine rather than by whoever ran the tool.
    """
    seen = {}

    class FakeProc:
        def poll(self):
            return 0                     # "already exited", so no kill path

        def wait(self, timeout=None):
            return 0

    def fake_popen(argv, **kw):
        seen.update(kw)
        seen["argv"] = argv
        return FakeProc()

    real = mr.subprocess.Popen
    mr.subprocess.Popen = fake_popen
    try:
        mr.launch_once("/A/Rack", "/p.vcv", 1.0)
    finally:
        mr.subprocess.Popen = real

    bad = 0
    bad += check(seen.get("stdin") is mr.subprocess.DEVNULL,
                 "Rack is launched with stdin closed",
                 f"stdin was {seen.get('stdin')!r}")
    bad += check("/p.vcv" in (seen.get("argv") or []),
                 "and it is given the patch to open", f"argv was {seen.get('argv')}")
    return bad


@patch.object(mr, "_coremidi_supported", new=lambda: True)
@patch.object(mr, "_load_coremidi_frameworks", side_effect=OSError("service unavailable"))
@patch.object(
    mr, "_create_coremidi_client",
    return_value=(Mock(MIDIClientDispose=Mock(return_value=0)), 17),
)
def test_run_rack_consumes_the_typed_launch_result(_create, _load) -> int:
    """The Launch.died field must survive the retry coordinator boundary."""
    class FakeCrash:
        retryable = False

    class RetryableCrash:
        retryable = True

    real_launch = mr.launch_once
    real_sleep = mr.time.sleep
    bad = 0
    try:
        mr.launch_once = lambda *a, **k: mr.Launch(
            "CARTOG wrote the map", "", [], False)
        got = mr.run_rack("/A/Rack", "/p.vcv", 1.0, attempts=1)
        bad += check(got == ("CARTOG wrote the map", ""),
                     "run_rack accepts a successful Launch value",
                     f"got {got!r}")

        calls = []
        mr.launch_once = lambda *a, **k: (
            calls.append(1) or mr.Launch(
                "died", "Rack died before it scanned", [FakeCrash()], True))
        mr.time.sleep = lambda *a, **k: None
        got = mr.run_rack("/A/Rack", "/p.vcv", 1.0, attempts=3)
        bad += check(len(calls) == 1 and got[1] ==
                     "Rack died before it scanned",
                     "a fatal typed crash preserves died and stops immediately",
                     f"calls={len(calls)}, got={got!r}")

        calls.clear()
        mr.launch_once = lambda *a, **k: (
            calls.append(1) or mr.Launch(
                "died before patch load", "transient startup crash",
                [RetryableCrash()], True))
        got = mr.run_rack("/A/Rack", "/p.vcv", 1.0, attempts=5)
        bad += check(len(calls) == mr.ABORT_ATTEMPTS and got[1] ==
                     f"{mr.ABORT_ATTEMPTS} launches died in CoreMIDI before "
                     "reaching the patch",
                     "a retryable typed death uses the bounded abort budget",
                     f"calls={len(calls)}, got={got!r}")

        calls.clear()
        mr.launch_once = lambda *a, **k: (
            calls.append(1) or mr.Launch(
                "Rack loaded the patch", "scan timed out", [], False))
        got = mr.run_rack("/A/Rack", "/p.vcv", 1.0, attempts=2)
        bad += check(len(calls) == 2 and got[1] ==
                     "2 launches, last: scan timed out",
                     "a non-died timeout consumes exactly the requested count",
                     f"calls={len(calls)}, got={got!r}")
    finally:
        mr.launch_once = real_launch
        mr.time.sleep = real_sleep
    return bad


def test_coremidi_preflight_is_unchanged_off_macos() -> int:
    with (patch.object(mr, "sys", Mock(platform="linux")),
          patch.object(mr, "_create_coremidi_client") as create):
        with mr.coremidi_hold():
            pass
        return check(not create.called, "non-macOS readiness path remains a no-op")


def test_coremidi_client_spans_range_launches() -> int:
    failed = mr.Launch("", "startup abort", [FakeCrash(["rtmidiInit"], True)], True)
    scanned = mr.Launch("CARTOG placed alongside 2 modules", "", [], False)
    bad = 0
    for status in (0, 1, OSError("dispose unavailable")):
        events = []
        outcomes = iter((failed, scanned))
        stderr = io.StringIO()

        def dispose(client):
            events.append(("dispose", client))
            if isinstance(status, OSError):
                raise status
            return status

        def acquire():
            events.append(("acquire", 17))
            return Mock(MIDIClientDispose=dispose), 17

        def launch(*args):
            events.append(("launch",))
            return next(outcomes)

        with (patch.object(mr, "_coremidi_supported", new=lambda: True),
              patch.object(mr, "_create_coremidi_client", side_effect=acquire),
              patch.object(mr, "launch_once", side_effect=launch),
              patch.object(mr.time, "sleep"),
              redirect_stderr(stderr)):
            result = mr.run_rack("/fake/Rack", "patch.vcv", 1.0, attempts=2)
        bad += check(events == [("acquire", 17), ("launch",), ("launch",),
                                ("dispose", 17)],
                     "one range client stays live across both launches", str(events))
        bad += check(result == (scanned.log, ""),
                     "the range scan keeps its outcome after disposal", str(result))
        messages = {0: "", 1: "CoreMIDI client cleanup failed (1, client=17)\n"}
        expected = (messages[status] if isinstance(status, int)
                    else "CoreMIDI client cleanup raised: dispose unavailable\n")
        bad += check(stderr.getvalue() == expected, "range cleanup reports its own outcome",
                     stderr.getvalue())
    return bad


class FakeCrash:
    """A crash report, as `crash_watch` would have read one."""

    def __init__(self, frames, retryable=False):
        self.frames, self.retryable = frames, retryable
        self.summary = " <- ".join(frames[:3])


class FakeRack:
    """A Rack that dies whenever a named module is in the patch it is given.

    Reads the patch off disk rather than being told what is in it, so the real
    `write_patch` is what decides which modules a launch carried -- a bisector
    tested against its own idea of the batch would pass while splitting the
    wrong list.
    """

    def __init__(self, deadly=(), crash_report=True, drops=()):
        self.deadly = set(deadly)     # takes Rack down
        self.drops = set(drops)       # loads, but Rack never places it
        self.crash_report = crash_report
        self.launches: list[list[str]] = []

    def run(self, rack, patch, scan_window, attempts=None):
        with open(patch) as f:
            models = [m["model"] for m in json.load(f)["modules"]]
        self.launches.append([m for m in models if m != "CARTOG"])
        hit = sorted(self.deadly & set(models))
        if hit:
            return "", f"Rack died before it scanned: {hit[0]}Widget"
        placed = len(models) - len(self.drops & set(models))
        return f"forge: CARTOG placed alongside {placed} modules\n", ""

    def crashes(self, mark, process="Rack"):
        if not self.crash_report or not self.launches:
            return []
        hit = sorted(self.deadly & set(self.launches[-1]))
        if not hit:
            return []
        return [FakeCrash([f"{hit[0]}Widget::{hit[0]}Widget",
                           "rack::window::Window::loadFont"])]


def with_fake_rack(fake, skip_file, fn):
    """Run `fn` with Rack, the crash reader and the skip list all faked out."""
    real = (mr.run_rack, mr.crash_watch.since, mr.SKIP_FILE)
    mr.run_rack, mr.crash_watch.since, mr.SKIP_FILE = (
        fake.run, fake.crashes, skip_file)
    try:
        return fn()
    finally:
        mr.run_rack, mr.crash_watch.since, mr.SKIP_FILE = real


def test_coremidi_transient_refusal_keeps_sweeping() -> int:
    fake = FakeRack()
    cf = Mock(CFStringCreateWithCString=Mock(return_value=1))
    midi = Mock(MIDIClientDispose=Mock(return_value=0))
    replies = iter(((-1, 0), (0, 17), (0, 18), (0, 19)))

    def create(name, notify, data, ref):
        status, client = next(replies)
        ref._obj.value = client
        return status

    def launch(rack, patch_path, scan_window):
        log, why = fake.run(rack, patch_path, scan_window)
        return mr.Launch(log, why, [], False)

    midi.MIDIClientCreate.side_effect = create
    models = {"Vendor": ["M01", "M02"], "Next": ["M03"]}
    portmap = {"modules": [{"plugin": vendor, "model": model, "params": MEASURED}
                           for vendor, names in models.items() for model in names]}
    stderr = io.StringIO()
    with (tempfile.TemporaryDirectory() as tmp,
          patch.object(mr, "_coremidi_supported", return_value=True),
          patch.object(mr, "_load_coremidi_frameworks", return_value=(cf, midi)),
          patch.object(mr.time, "sleep") as sleep,
          patch.object(mr, "launch_once", side_effect=launch),
          patch.object(mr.crash_watch, "since") as crashes,
          patch.object(mr, "SKIP_FILE", os.path.join(tmp, "skip.json")),
          patch.object(mr, "MAX_BATCH", 1),
          patch.object(mr, "rack_binary", return_value="/fake/Rack"),
          patch.object(mr, "installed_plugins", return_value=list(models)),
          patch.object(mr, "installed_modules", side_effect=models.__getitem__),
          patch.object(mr, "read_portmap", return_value=portmap),
          redirect_stderr(stderr)):
        code = mr.main(["measure_ranges.py", "--all"])
        bad = check(code == 0 and fake.launches == [["M01"], ["M02"], ["M03"]],
                    "a transient refusal keeps later batches and vendors in the sweep",
                    f"exit={code}, launches={fake.launches}")
        bad += check(not crashes.called and not os.path.exists(mr.SKIP_FILE),
                     "transient refusal writes no skip entries")
    bad += check(sleep.call_args_list == [call(0.5)] and
                 midi.MIDIClientCreate.call_count == 4 and
                 midi.MIDIClientDispose.call_args_list == [call(17), call(18), call(19)],
                 "only the refused registration is retried")
    bad += check(stderr.getvalue() == "CoreMIDI client acquired after 2 attempts\n",
                 "recovery reports the number of attempts", stderr.getvalue())
    return bad


def test_coremidi_refusal_aborts_batch_and_sweep() -> int:
    cf = Mock(CFStringCreateWithCString=Mock(return_value=1))
    midi = Mock()
    create = midi.MIDIClientCreate
    create.return_value = -1
    refusal = "CoreMIDI client creation failed after 3 attempts (-1, client=0)"
    report = FakeCrash(["UnrelatedWidget::UnrelatedWidget"])
    bad = 0
    with (tempfile.TemporaryDirectory() as tmp,
          patch.object(mr, "_coremidi_supported", new=lambda: True),
          patch.object(mr, "_load_coremidi_frameworks", return_value=(cf, midi)),
          patch.object(mr.time, "sleep") as sleep,
          patch.object(mr, "launch_once", side_effect=AssertionError("Rack launched")) as launch,
          patch.object(mr.crash_watch, "since") as crashes,
          patch.object(mr, "SKIP_FILE", os.path.join(tmp, "skip-cli.json")),
          patch.object(mr, "rack_binary", return_value="/fake/Rack"),
          patch.object(mr, "read_portmap", return_value={"modules": []})):
        empty = mr.measure_batch("/fake/Rack", "Vendor", [], 1.0)
        bad += check(empty == mr.Batch([], [], []) and not create.called,
                     "an empty batch needs no preflight")
        for models, reports in ((["M01", "M02"], [report]), (["M01"], [])):
            create.reset_mock()
            sleep.reset_mock()
            crashes.reset_mock()
            crashes.return_value = reports
            skip_file = os.path.join(tmp, f"skip-{len(models)}.json")
            with patch.object(mr, "SKIP_FILE", skip_file):
                try:
                    mr.measure_batch("/fake/Rack", "Vendor", models, 1.0)
                except mr.CoreMidiUnavailable as exc:
                    bad += check(str(exc) == refusal,
                                 "the batch reports exhaustion as an infrastructure error")
                else:
                    bad += check(False, "the batch propagates the infrastructure error")
            bad += check(create.call_count == 3 and sleep.call_args_list == [call(0.5), call(1.0)]
                         and not crashes.called and not launch.called,
                         "refusal stops before bisection, launch or crash attribution")
            bad += check(not os.path.exists(skip_file), "refusal writes no skip entries")

        create.reset_mock()
        crashes.reset_mock()
        crashes.return_value = [report]
        stderr = io.StringIO()
        with (patch.object(mr, "installed_plugins", return_value=["Vendor", "Next"]),
              patch.object(mr, "installed_modules", return_value=["M01", "M02"]) as installed,
              redirect_stderr(stderr)):
            code = mr.main(["measure_ranges.py", "--all"])
        bad += check(code == 2 and stderr.getvalue() ==
                     f"Vendor: CoreMIDI preflight failed before Rack launch: {refusal}\n",
                     "the CLI reports the infrastructure failure")
        bad += check(installed.call_count == 1 and create.call_count == 3
                     and not crashes.called and not midi.MIDIClientDispose.called
                     and not os.path.exists(mr.SKIP_FILE),
                     "the CLI stops the sweep and writes no skip entries")
    return bad


def test_one_bad_widget_costs_one_module_not_the_vendor() -> int:
    """A crashing module is bisected out; the rest of the vendor is measured.

    This is the whole reason batching exists. A sweep that entered each vendor
    whole crashed Rack sixteen times in one run and lost every module of every
    vendor it crashed in -- 148 modules riding on the worst one. Placed in the
    middle of fifty deliberately, so a bisector that only ever recursed into
    the first half would still be caught.
    """
    bad = 0
    models = [f"M{i:02d}" for i in range(50)]
    fake = FakeRack(deadly={"M27"})
    with tempfile.TemporaryDirectory() as tmp:
        skip = os.path.join(tmp, "skip.json")
        got = with_fake_rack(fake, skip, lambda: mr.measure_batch(
            "/A/Rack", "Vendor", list(models), 5.0))

        bad += check(got.skipped == ["M27"],
                     "the crashing module is the one that is lost",
                     f"skipped {got.skipped}")
        bad += check(sorted(got.measured) == [m for m in models if m != "M27"],
                     "and every other module of the vendor is measured",
                     f"measured {len(got.measured)} of 49")
        bad += check(got.failed == [],
                     "with nothing left in limbo", f"failed {got.failed}")

        # The point is the COST, not just the outcome: a harness that fell back
        # to one launch per module would also pass the assertions above while
        # turning a 50-module vendor into 50 launches.
        bad += check(len(fake.launches) < 25,
                     "and isolating it costs a bisect, not a launch per module",
                     f"took {len(fake.launches)} launches for 50 modules")

        with open(skip) as f:
            recorded = json.load(f)
        bad += check(recorded.get("Vendor/M27", {}).get("widget") == "M27Widget",
                     "the widget that did it is named in the skip list",
                     f"recorded {recorded}")
    return bad


def test_a_partial_scan_is_not_a_success() -> int:
    """CARTOG seeing SOME of the batch does not measure the rest.

    A module Rack declines to place leaves a launch that ran, scanned, wrote a
    map and looks clean. Counting that as measured records the dropped module
    as done while it still carries whatever an older scanner left -- the exact
    shape of failure `stale_scans` exists to catch after the fact.
    """
    bad = 0
    fake = FakeRack(drops={"M03"})
    with tempfile.TemporaryDirectory() as tmp:
        got = with_fake_rack(fake, os.path.join(tmp, "skip.json"),
                             lambda: mr.measure_batch(
                                 "/A/Rack", "Vendor",
                                 [f"M{i:02d}" for i in range(8)], 5.0))
        bad += check("M03" not in got.measured,
                     "the module Rack never placed is not reported measured",
                     f"measured {got.measured}")
        bad += check(len(got.measured) == 7,
                     "and the seven it did place are", f"got {got.measured}")
        bad += check(got.failed == ["M03"],
                     "the dropped one is reported as unmeasured",
                     f"failed {got.failed}")
    return bad


def test_a_launch_that_merely_failed_is_never_written_down() -> int:
    """No crash report, no skip. The list records modules, not bad afternoons.

    A skip list is permanent and nothing rechecks it, so a module written into
    it on the strength of a wedged launch is a module the library loses for
    good. A crash report is evidence about the module; a launch that failed
    with none is evidence about the machine.
    """
    bad = 0
    fake = FakeRack(deadly={"M02"}, crash_report=False)
    with tempfile.TemporaryDirectory() as tmp:
        skip = os.path.join(tmp, "skip.json")
        got = with_fake_rack(fake, skip, lambda: mr.measure_batch(
            "/A/Rack", "Vendor", ["M00", "M01", "M02", "M03"], 5.0))
        bad += check(got.skipped == [],
                     "nothing is written to the skip list without a report",
                     f"skipped {got.skipped}")
        bad += check(got.failed == ["M02"],
                     "the module is reported as unmeasured instead",
                     f"failed {got.failed}")
        bad += check(not os.path.exists(skip),
                     "and the skip list is not even created")
    return bad


def test_a_known_crasher_is_not_launched_again() -> int:
    """Once a module is on the list, no later sweep meets it."""
    bad = 0
    skips = {"Vendor/M01": {"widget": "M01Widget", "why": "took Rack down"}}
    bad += check(mr.is_skipped(skips, "Vendor", "M01"),
                 "a listed module is recognised")
    bad += check(not mr.is_skipped(skips, "Vendor", "M02"),
                 "and an unlisted one is not")
    bad += check(not mr.is_skipped(skips, "Other", "M01"),
                 "keyed by plugin too, so two vendors' M01 stay distinct")
    return bad


def test_an_oversized_vendor_is_entered_in_chunks() -> int:
    """No single launch carries more than MAX_BATCH modules.

    A patch is cheap to write and a launch is not, but a launch carrying a
    vendor whole is one that has to be redone whole every time anything about
    it goes wrong. This is the bound on that.
    """
    bad = 0
    fake = FakeRack()
    # Against a cap this test SETS, not against `mr.MAX_BATCH` as it happens to
    # be. Asserting `biggest <= mr.MAX_BATCH` reads the same constant the code
    # does, so raising the cap to a million satisfies both sides and the check
    # goes green on the very change it exists to catch. Verified: that sabotage
    # was the one of four this file did not notice.
    cap, real = 10, mr.MAX_BATCH
    mr.MAX_BATCH = cap
    try:
        with tempfile.TemporaryDirectory() as tmp:
            with_fake_rack(fake, os.path.join(tmp, "skip.json"),
                           lambda: mr.measure_batch(
                               "/A/Rack", "Vendor",
                               [f"M{i:03d}" for i in range(148)], 5.0))
    finally:
        mr.MAX_BATCH = real
    biggest = max(len(l) for l in fake.launches)
    bad += check(biggest <= cap,
                 f"no launch carries more than the cap of {cap}",
                 f"one carried {biggest}")
    bad += check(biggest > 1,
                 "and it chunks rather than falling back to one at a time",
                 f"biggest launch was {biggest}")
    bad += check(sum(len(l) for l in fake.launches) == 148,
                 "with every module carried exactly once on a clean vendor",
                 f"carried {sum(len(l) for l in fake.launches)}")
    bad += check(2 <= real <= 64,
                 "and the shipped default is a bound, not a formality",
                 f"MAX_BATCH ships as {real}")
    return bad


# Four controls as CARTOG actually measured them, covering the three curve
# shapes a Rack param can have and one that records no curve at all. Copied
# from a real scan rather than invented, so the check is against the numbers
# vendors really configure -- an invented exponential proves the arithmetic and
# not that the scanner writes what it read.
MEASURED = [
    # exponential: 2^v Hz, the shape every Mutable filter uses
    {"name": "Frequency", "minValue": 4.321928, "maxValue": 14.287712,
     "defaultValue": 14.287712, "unit": " Hz", "displayBase": 2.0,
     "displayMultiplier": 1.0, "displayOffset": 0.0},
    # exponential with a multiplier: semitones above C4
    {"name": "Frequency", "minValue": -54.0, "maxValue": 54.0,
     "defaultValue": 0.0, "unit": " Hz", "displayBase": 1.059463,
     "displayMultiplier": 261.62561, "displayOffset": 0.0},
    # linear with a multiplier, written because the multiplier is not 1
    {"name": "Pulse width", "minValue": 0.01, "maxValue": 0.99,
     "defaultValue": 0.5, "unit": "%", "displayBase": 0.0,
     "displayMultiplier": 100.0, "displayOffset": 0.0},
    # a unit and no curve at all: the identity, deliberately not recorded
    {"name": "Level", "minValue": 0.0, "maxValue": 10.0, "defaultValue": 5.0,
     "unit": " V"},
]


def test_a_recorded_conversion_has_to_invert() -> int:
    """A physical value placed through the map has to come back as itself.

    What this catches is a conversion that cannot be undone -- most of all a
    zero multiplier, which reads as a perfectly ordinary linear control and
    maps every knob position in the range onto one physical value, so nothing
    downstream can place a number on it at all.

    What it does NOT catch, established by trying it: displayBase recorded
    with the wrong sign. Negating it turns Rack's exponential into a logarithm
    and back, and each is a faithful inverse of the other, so the round trip
    closes on a conversion that puts "cutoff 40 Hz" somewhere else entirely.
    Nothing here can catch that, because both readings are self-consistent;
    catching it needs CARTOG to record what Rack itself displays at a known
    position, so the map can be checked against Rack rather than against its
    own arithmetic. Until then this is an invertibility check and is described
    as one, rather than as a proof the numbers are right.
    """
    bad = 0
    good = {"modules": [{"plugin": "V", "model": "M", "scan": 5,
                         "params": MEASURED}]}
    bad += check(mr.round_trip_faults(good) == [],
                 "the four real measured shapes all round-trip",
                 f"faults: {mr.round_trip_faults(good)}")

    # A multiplier of zero: every position reads as `displayOffset`, and no
    # physical value can be placed back onto the control.
    broken = json.loads(json.dumps(good))
    broken["modules"][0]["params"][0]["displayMultiplier"] = 0.0
    faults = mr.round_trip_faults(broken)
    bad += check(len(faults) == 1 and "Frequency" in faults[0],
                 "a conversion that cannot be undone is caught",
                 f"faults: {faults}")

    # The limit, asserted rather than left as a comment: if this ever starts
    # failing, the check got stronger and the docstring above is out of date.
    signflip = json.loads(json.dumps(good))
    signflip["modules"][0]["params"][0]["displayBase"] = -2.0
    bad += check(mr.round_trip_faults(signflip) == [],
                 "and a sign-flipped curve is knowingly NOT caught",
                 f"faults: {mr.round_trip_faults(signflip)}")

    # A scan too old to have looked is not held to it: below scan 5 an absent
    # conversion means nobody asked, so there is nothing to invert.
    old = json.loads(json.dumps(broken))
    old["modules"][0]["scan"] = 4
    bad += check(mr.round_trip_faults(old) == [],
                 "and a scan that predates units is not judged by them",
                 f"faults: {mr.round_trip_faults(old)}")
    return bad


def test_units_yield_counts_both_numbers() -> int:
    """A vendor that records no units is a measurement, not a failed rescan."""
    book = {"modules": [
        {"plugin": "V", "model": "A", "scan": 5, "params": MEASURED},
        {"plugin": "V", "model": "B", "scan": 5,
         "params": [{"name": "Knob", "minValue": 0.0, "maxValue": 1.0}]},
        {"plugin": "V", "model": "C", "scan": 4,
         "params": [{"name": "Knob", "unit": " Hz"}]},
        {"plugin": "V", "model": "D", "scan": 5, "params": []},
    ]}
    known, carrying = mr.with_units(book)
    bad = 0
    bad += check(known == 2, "only units-aware scans with params are counted",
                 f"known={known}")
    bad += check(carrying == 1, "and only one of them recorded a unit",
                 f"carrying={carrying}")
    return bad


def main() -> int:
    bad = 0
    for fn in (test_scanner_is_last, test_portmap_is_a_list,
               test_explicit_model_selectors_are_pack_bound,
               test_invalid_explicit_selection_never_checks_or_launches_rack,
               test_shortfall_names_what_is_missing,
               test_a_module_left_by_an_older_scanner_is_named,
               test_scan_is_read_from_racks_own_log,
               test_the_launch_is_a_plain_exec,
               test_the_crash_report_outranks_the_scraped_log,
               test_a_coremidi_abort_is_recognised_by_its_stack,
               test_launch_closes_stdin,
               test_run_rack_consumes_the_typed_launch_result,
               test_coremidi_transient_refusal_keeps_sweeping,
               test_coremidi_refusal_aborts_batch_and_sweep,
               test_coremidi_client_spans_range_launches,
               test_coremidi_preflight_is_unchanged_off_macos,
               test_one_bad_widget_costs_one_module_not_the_vendor,
               test_a_partial_scan_is_not_a_success,
               test_a_launch_that_merely_failed_is_never_written_down,
               test_a_known_crasher_is_not_launched_again,
               test_an_oversized_vendor_is_entered_in_chunks,
               test_a_recorded_conversion_has_to_invert,
               test_units_yield_counts_both_numbers):
        print(f"{fn.__name__}:")
        bad += fn()
    print("\n" + ("all good" if bad == 0 else f"FAILED ({bad})"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
