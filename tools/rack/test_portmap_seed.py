#!/usr/bin/env python3
"""What the shipped ranges must do, and must never do.

The machine that generates a seed already has every range in its own scan, so
a count taken there is identical whether the seed works or is ignored
entirely. Every case below therefore supplies its own paths and tests the
machine that has NOT scanned -- which is the only machine the seed exists for.
"""

from __future__ import annotations

import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import portmap_seed  # noqa: E402

FAILED = 0


def ok(msg: str) -> None:
    print(f"  ok     {msg}")


def wrong(msg: str) -> None:
    global FAILED
    FAILED += 1
    print(f"  WRONG  {msg}")


def check(cond: bool, msg: str) -> None:
    ok(msg) if cond else wrong(msg)


def write(path: str, entries: list) -> str:
    with open(path, "w") as f:
        json.dump({"modules": entries}, f)
    return path


def entry(plugin, model, version, scan, lo=None):
    params = [{"index": 0, "name": "Freq", "kind": "knob"}]
    if lo is not None:
        params[0]["minValue"] = lo
        params[0]["maxValue"] = -lo
    return {"plugin": plugin, "model": model, "pluginVersion": version,
            "scan": scan, "params": params}


def inv_of(slug: str, version: str) -> dict:
    return {slug: {"version": version, "modules": {}}}


def main() -> int:
    tmp = tempfile.mkdtemp()
    seed = os.path.join(tmp, "seed.json")
    local = os.path.join(tmp, "local.json")
    absent = os.path.join(tmp, "nothing.json")

    # The case the whole file exists for: a machine that has never scanned.
    write(seed, [entry("Befaco", "EvenVCO", "2.4", 4, -54.0)])
    got = portmap_seed.entries(inv_of("Befaco", "2.4"), seed, absent)
    check(len(got) == 1 and portmap_seed.has_ranges(got[0]),
          "a machine with no scan of its own still gets shipped ranges")

    # A local scan is this machine's own truth and outranks what we shipped.
    write(local, [entry("Befaco", "EvenVCO", "2.4", 4, -12.0)])
    got = portmap_seed.entries(inv_of("Befaco", "2.4"), seed, local)
    check(len(got) == 1 and got[0]["params"][0]["minValue"] == -12.0,
          "a local scan wins over the shipped entry for the same module")

    # Wrong bounds are worse than none: a vendor update can renumber params,
    # so a version that does not match exactly is ignored, not approximated.
    got = portmap_seed.entries(inv_of("Befaco", "2.5"), seed, absent)
    check(got == [],
          "a shipped entry is dropped when the installed version differs")

    write(local, [entry("Befaco", "EvenVCO", "2.4", 5, -12.0)])
    got = portmap_seed.entries(inv_of("Befaco", "2.5"), absent, local)
    check(got == [],
          "a stale local scan is dropped when the installed version differs")

    # Ranges only started being recorded at scan 4. A local block written by
    # an older scanner has none, so preferring it would discard real bounds.
    write(local, [entry("Befaco", "EvenVCO", "2.4", 3)])
    got = portmap_seed.entries(inv_of("Befaco", "2.4"), seed, local)
    check(len(got) == 1 and portmap_seed.has_ranges(got[0]),
          "a shipped scan-4 entry outranks a local scan-3 one that has none")

    # A module the seed has never heard of must still arrive from the scan.
    write(local, [entry("Bogaudio", "VCO", "2.0", 4, -30.0)])
    got = portmap_seed.entries(inv_of("Bogaudio", "2.0"), seed, local)
    check(len(got) == 1 and got[0]["plugin"] == "Bogaudio",
          "a locally scanned module absent from the seed still arrives")

    # A fresh checkout has no seed and a fresh machine has no scan; neither is
    # an error, and neither may raise.
    check(portmap_seed.entries(inv_of("Befaco", "2.4"), absent, absent) == [],
          "no seed and no scan yields nothing rather than an exception")

    # Without an inventory there is nothing to check a version against, so the
    # gate must not silently pass everything through as if it had matched.
    got = portmap_seed.entries(None, seed, absent)
    check(len(got) == 1,
          "with no inventory to check against, shipped entries are still read")

    port_only = entry("A", "PortOnly", "1.0", 5)
    port_only["outputs"] = [{"index": 0, "name": "White noise"}]
    write(local, [entry("A", "WithRange", "1.0", 4, -5.0),
                  entry("A", "NoRange", "1.0", 4), port_only])
    out = os.path.join(tmp, "exported.json")
    got = portmap_seed.export(out, local)
    with open(out, encoding="utf-8") as stream:
        kept = json.load(stream)["modules"]
    check(got["modules"] == 2 and [row["model"] for row in kept] == ["PortOnly", "WithRange"],
          "export retains measured port-only rows and drops empty rows")

    # A corrupt map is a reason to have no shipped ranges, never a crash in
    # the middle of building an inventory.
    with open(seed, "w") as f:
        f.write("{not json")
    check(portmap_seed.entries(inv_of("Befaco", "2.4"), seed, absent) == [],
          "an unreadable seed is ignored rather than raising")

    # Core records no version, because it is compiled into Rack rather than
    # installed as a plugin directory. An exact-version match can therefore
    # never succeed for it, and every scanned Core block -- the audio and MIDI
    # interfaces every patch needs to be heard -- was silently discarded.
    write(local, [entry("Core", "AudioInterface", "2.6.6", 3)])
    got = portmap_seed.entries(inv_of("Core", ""), absent, local)
    check([e["model"] for e in got] == ["AudioInterface"],
          "a plugin that reports no version admits its scanned block")

    # The exact match still governs everything that DOES report a version: a
    # vendor update can renumber ports, and a wrong index is worse than none.
    write(local, [entry("JW-Modules", "Quantizer", "2.0.43", 3)])
    check(portmap_seed.entries(inv_of("JW-Modules", "2.0.45"), absent, local) == [],
          "a stale block is still dropped when the installed version differs")
    check(len(portmap_seed.entries(inv_of("JW-Modules", "2.0.43"), absent, local)) == 1,
          "a matching block is still kept")

    # A plugin the entry names but this machine does not have stays refused,
    # rather than falling through the no-version path.
    check(portmap_seed.entries(inv_of("Befaco", "2.4"), absent, local) == [],
          "an uninstalled plugin is refused, not admitted")

    # A campaign pins which scan a run was generated against by pointing
    # FORGE_PORTMAP at a frozen map. It must reach the fold, and a typo must
    # stop the run rather than quietly becoming "no local scan" -- which would
    # make the arm under test indistinguishable from the arm without it.
    pinned = os.path.join(tmp, "pinned.json")
    write(local, [entry("Befaco", "EvenVCO", "2.4", 3)])
    write(pinned, [entry("Befaco", "Rampage", "2.4", 3)])
    inv = inv_of("Befaco", "2.4")
    saved = os.environ.pop(portmap_seed.LOCAL_PATH_ENV, None)
    original = portmap_seed.LOCAL_PATH
    portmap_seed.LOCAL_PATH = local
    try:
        check([e["model"] for e in portmap_seed.entries(inv, absent)] == ["EvenVCO"],
              "with FORGE_PORTMAP unset the live map is folded")
        os.environ[portmap_seed.LOCAL_PATH_ENV] = pinned
        check([e["model"] for e in portmap_seed.entries(inv, absent)] == ["Rampage"],
              "FORGE_PORTMAP pins which map is folded")
        os.environ[portmap_seed.LOCAL_PATH_ENV] = os.path.join(tmp, "typo.json")
        raised = False
        try:
            portmap_seed.entries(inv, absent)
        except SystemExit as exc:
            raised = portmap_seed.LOCAL_PATH_ENV in str(exc)
        check(raised, "a FORGE_PORTMAP that names no file stops the run")
        os.environ[portmap_seed.LOCAL_PATH_ENV] = pinned
        check([e["model"] for e in portmap_seed.entries(inv, absent, local)] == ["EvenVCO"],
              "an explicit local_path still outranks the environment")
    finally:
        portmap_seed.LOCAL_PATH = original
        os.environ.pop(portmap_seed.LOCAL_PATH_ENV, None)
        if saved is not None:
            os.environ[portmap_seed.LOCAL_PATH_ENV] = saved

    # A map that exists and will not parse is a fault, not a fresh machine.
    # It costs three quarters of the known ports and reads exactly like a
    # machine that never scanned, so it must say so on stderr.
    import contextlib
    import io
    torn = os.path.join(tmp, "torn.json")
    with open(torn, "w") as f:
        f.write('{"modules": [{"plugin": "Befaco", "name": "x", "')
    noise = io.StringIO()
    with contextlib.redirect_stderr(noise):
        got = portmap_seed.entries(inv_of("Befaco", "2.4"), absent, torn)
    check(got == [], "a torn map yields no entries")
    check("cannot be read" in noise.getvalue() and torn in noise.getvalue(),
          "a torn map says so on stderr instead of looking like a fresh machine")

    quiet = io.StringIO()
    with contextlib.redirect_stderr(quiet):
        portmap_seed.entries(inv_of("Befaco", "2.4"), absent, absent)
    check(quiet.getvalue() == "",
          "a machine that never scanned stays silent")

    print()
    print("all good" if not FAILED else f"{FAILED} wrong")
    return 1 if FAILED else 0


if __name__ == "__main__":
    raise SystemExit(main())
