#!/usr/bin/env python3
"""Run pulp-editor-ab-probe on the fixture plug-in and check what it reports.

Each case runs the probe on EditorAbFixture.clap in one fixture mode and asserts the field that
mode is built to move, so a probe that stops seeing the behaviour fails here. Every assertion is
two-sided: the well-behaved mode must read clean and the bad mode must read flagged.

  test_probe_fixture.py --probe <pulp-editor-ab-probe> --fixture <EditorAbFixture.clap>
                        [--windowed] [--case NAME ...]

Without --windowed only cases that open no window run (the probe is given --no-editor, or it
exits before loading the plug-in). --windowed runs the cases that open the editor in an
off-screen window instead.
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

CASES = {}


def case(windowed=False):
    def reg(fn):
        CASES[fn.__name__] = (fn, windowed)
        return fn
    return reg


class Ctx:
    def __init__(self, probe, fixture, tmp):
        self.probe = probe
        self.fixture = fixture
        self.tmp = Path(tmp)
        self.n = 0

    def run(self, mode, *args, editor=False, bundle=None, script=None, timeout=90):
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
            sp.write_text(script)
            cmd += ["--script", str(sp)]
        env = dict(os.environ, EDITOR_AB_FIXTURE_MODE=mode)
        p = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=timeout)
        data = None
        if out.exists():
            try:
                data = json.loads(out.read_text())
            except json.JSONDecodeError as e:
                data = {"_unparsable": str(e)}
        return p.returncode, data, p.stderr, d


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
    check(f, rc == 0, f"exit {rc}: {err.strip()}")
    if d is None:
        return f + ["no JSON written"]
    if "_unparsable" in d:
        return f + [f"probe JSON does not parse: {d['_unparsable']}"]
    check(f, d.get("schema_version") == 2, f"schema_version {d.get('schema_version')!r}")
    check(f, d.get("plugin") == 'Editor "AB" \\ Fixture', f"plugin {d.get('plugin')!r}")
    check(f, d.get("bundle") == str(bundle), f"bundle {d.get('bundle')!r}")
    check(f, str(bundle) in d.get("loaded_images", ""), "loaded_images lacks the bundle path")
    return f


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--probe", required=True)
    ap.add_argument("--fixture", required=True)
    ap.add_argument("--windowed", action="store_true")
    ap.add_argument("--case", action="append", default=[])
    args = ap.parse_args()
    names = args.case or [n for n, (_, w) in CASES.items() if w == args.windowed]
    failed = 0
    with tempfile.TemporaryDirectory(prefix="editor-ab-fixture-") as tmp:
        ctx = Ctx(args.probe, Path(args.fixture).resolve(), tmp)
        for name in names:
            fn, _ = CASES[name]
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
