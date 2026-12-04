#!/usr/bin/env python3
"""editor_ab: is plug-in build B's editor at least as good as build A's? N interleaved runs of
pulp-editor-ab-probe per build at each backing scale, then a table and a set of gates.

A is the reference: the Pulp-UI build for a UI-stack change or a pin bump, or the build from the
pinned main for an ordinary change. B is the candidate. Each lower-is-better metric passes when
median(B) <= median(A) + A/A floor + epsilon, where the floor is the spread of A's own runs. The
behaviour gates are absolute; each names the failure it is built to catch:

  input-handler-frames  no drawable taken and no present made inside an input handler or a
                        resize step (a synchronous paint per event blocks the main thread)
  present-per-refresh   presents closer than half a display refresh (outside editor open) no more
                        often than in A's worst run
  attach-frames         drawables taken while the editor is created and attached <= max(1, A's)
  resize-one-frame      live resize presents at most one frame per step (median), max <= A's
  idle-static           where A's content is static in a watch step, B presents nothing there
  animation-parity      where A animates in a watch step (>= 10 changed frames), B changes at
                        least half as many frames (an editor that stops animating is not faster)
  audio-unchanged       editor-closed output RMS within 0.05 dB of A, no block over budget
  state                 every run restores every parameter

The first run of each build is the cold load and is reported on its own row; the warm load row
uses the remaining runs, so one cold outlier cannot widen the floor until nothing can fail.

Usage:
  editor_ab.py --a A.clap --b B.clap --format clap|au|vst3 --script editor.script
               [--runs 10] [--scales 1,2] [--instrument] [--out-dir DIR] [--label NAME]
               [--probe PATH]
  editor_ab.py --evaluate DIR/LABEL-runs.json      (re-judge saved runs, no probe)

Open time is create to the first presented frame with content (the first drawRect of a
CPU-drawn editor): attach time alone flatters a stack that attaches before it can draw.

The script must hold at least one `watch` step for the idle and animation gates; without one
they report INCONCLUSIVE. Exit: 0 every gate passed, 1 a gate failed, 3 inconclusive only,
2 setup error (probe missing, a run failed, the wrong binary was measured).
"""
from __future__ import annotations

import argparse
import json
import math
import statistics
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent

NOT_INTERACTION = ("audio_editor_closed", "editor_open", "state", "end")


def interaction(name: str) -> bool:
    return name not in NOT_INTERACTION and not name.startswith("idle") and not name.startswith("watch")


def steps(run, pred):
    return [s for s in run["steps"] if pred(s["name"])]


def ssum(run, pred, key):
    return sum(s.get(key, 0) for s in steps(run, pred))


def smax(run, pred, key):
    v = [s.get(key, 0) for s in steps(run, pred)]
    return max(v) if v else 0.0


def resize_frames(run):
    return [f for s in run["steps"] for f in s.get("resize_step_frames", [])]


# (metric, reader, epsilon, gated). Gated metrics are lower-is-better and judged against A.
METRICS = [
    # Open = create to the first presented frame with content (or the first drawRect of a CPU
    # editor): the moment a user sees the editor, whichever UI stack drew it.
    ("editor_open_to_content_ms", lambda r: r.get("editor_first_content_ms", -1) if r.get("editor_first_content_ms", -1) >= 0 else None, 2.0, True),
    ("load_ms_warm", None, 1.0, True),            # computed from runs 1..N, see summarize()
    ("max_rss_mb", lambda r: r["max_rss_bytes"] / 1048576, 4.0, True),
    ("interaction_main_ms", lambda r: ssum(r, interaction, "event_ms_total"), 2.0, True),
    ("interaction_main_ms_max_event", lambda r: smax(r, interaction, "event_ms_max"), 1.0, True),
    ("interaction_presents", lambda r: ssum(r, interaction, "presents"), 2.0, True),
    ("interaction_cpu_ms", lambda r: ssum(r, interaction, "cpu_ms"), 10.0, True),
    ("idle_cpu_ms", lambda r: ssum(r, lambda n: n.startswith("idle"), "cpu_ms"), 10.0, True),
    ("resize_step_main_ms_p95", lambda r: (lambda v: sorted(v)[int(0.95 * (len(v) - 1))] if v else 0.0)(
        [m for s in r["steps"] for m in s.get("resize_step_main_ms", [])]), 1.0, True),
    # 0.5 ms is a fifth of a 128-sample block at 48 kHz: below that, p99 moves with host load.
    ("block_ms_p99_editor_in_use", lambda r: smax(r, interaction, "block_ms_p99"), 0.5, True),
    # Informational: not comparable across UI stacks or not lower-is-better.
    ("interaction_inval_full", lambda r: ssum(r, interaction, "inval_full"), 0.0, False),
    ("editor_create_to_attached_ms", lambda r: r["editor_open_ms"], 0.0, False),
    ("editor_first_drawable_ms", lambda r: r["editor_first_frame_ms"], 0.0, False),
    ("interaction_cpu_draws", lambda r: ssum(r, interaction, "cpu_draws"), 0.0, False),
    ("latency_samples", lambda r: r["latency_samples"], 0.0, False),
    ("output_rms_db_editor_closed", lambda r: r.get("output_rms_db_editor_closed", float("nan")), 0.0, False),
]


def median(v):
    v = [x for x in v if x is not None and not (isinstance(x, float) and math.isnan(x))]
    return statistics.median(v) if v else None


def spread(v):
    v = [x for x in v if x is not None]
    return (max(v) - min(v)) if len(v) > 1 else 0.0


def summarize(a_runs, b_runs):
    """Metric rows: medians, A/A floor, verdict for gated metrics."""
    rows = []
    for name, get, eps, gated in METRICS:
        if name == "load_ms_warm":
            va = [r["load_ms"] for r in a_runs[1:]] or [r["load_ms"] for r in a_runs]
            vb = [r["load_ms"] for r in b_runs[1:]] or [r["load_ms"] for r in b_runs]
        else:
            va, vb = [get(r) for r in a_runs], [get(r) for r in b_runs]
        ma, mb, floor = median(va), median(vb), spread(va)
        verdict = "info"
        if gated:
            if ma is None or mb is None:
                verdict = "INCONCLUSIVE"
            else:
                verdict = "pass" if mb <= ma + floor + eps else "FAIL"
        rows.append({"metric": name, "a": ma, "b": mb, "floor": floor, "eps": eps, "verdict": verdict})
    cold = {"metric": "load_ms_cold (run 0)", "a": a_runs[0]["load_ms"], "b": b_runs[0]["load_ms"],
            "floor": 0.0, "eps": 0.0, "verdict": "info"}
    rows.append(cold)
    return rows


def watch_steps(run):
    return {s["name"]: s for s in run["steps"] if s.get("watch_frames", 0) or "watch" in s.get("note", "")}


def gates(a_runs, b_runs):
    """Behaviour gates. Each: name, verdict (pass/FAIL/INCONCLUSIVE/n/a), evidence."""
    out = []

    def g(name, verdict, evidence):
        out.append({"gate": name, "verdict": verdict, "evidence": evidence})

    def handler_frames(r):
        return sum(s.get("drawables_in_handler", 0) + s.get("presents_in_handler", 0)
                   for s in r["steps"] if interaction(s["name"]))
    worst = max(handler_frames(r) for r in b_runs)
    g("input-handler-frames", "pass" if worst == 0 else "FAIL",
      f"B worst run: {worst} drawables/presents inside input handlers or resize steps "
      f"(A worst: {max(handler_frames(r) for r in a_runs)})")

    def close_presents(r):
        return sum(s.get("presents_within_half_refresh", 0) for s in r["steps"] if s["name"] != "editor_open")
    # The reference itself presents twice in a refresh now and then (a resize, a late frame), so
    # the limit is the worst A run, not zero.
    b_close = median([close_presents(r) for r in b_runs])
    a_worst = max(close_presents(r) for r in a_runs)
    g("present-per-refresh", "pass" if b_close <= a_worst else "FAIL",
      f"B median presents closer than half a refresh: {b_close} (limit: A worst run {a_worst})")

    a_att = max(r.get("attach_frames", -1) for r in a_runs)
    b_att = median([r.get("attach_frames", -1) for r in b_runs])
    if b_att is None or b_att < 0:
        g("attach-frames", "INCONCLUSIVE", "probe did not report attach_frames")
    else:
        g("attach-frames", "pass" if b_att <= max(1, a_att) else "FAIL",
          f"B median drawables during create+attach: {b_att} (limit max(1, A max {a_att}))")

    b_rf = [f for r in b_runs for f in resize_frames(r)]
    a_rf = [f for r in a_runs for f in resize_frames(r)]
    if not b_rf:
        g("resize-one-frame", "INCONCLUSIVE", "no live_resize step in the script")
    elif sum(b_rf) == 0 and all(r and ssum(r, lambda n: n == "live_resize", "cpu_draws") for r in b_runs):
        g("resize-one-frame", "INCONCLUSIVE", "B draws on the CPU (no Metal frames to count)")
    else:
        ok = statistics.median(b_rf) <= 1 and max(b_rf) <= max(1, max(a_rf) if a_rf else 1)
        g("resize-one-frame", "pass" if ok else "FAIL",
          f"B frames per resize step median {statistics.median(b_rf)} max {max(b_rf)} "
          f"(A median {statistics.median(a_rf) if a_rf else 'n/a'} max {max(a_rf) if a_rf else 'n/a'})")

    wa = [watch_steps(r) for r in a_runs]
    wb = [watch_steps(r) for r in b_runs]
    names = sorted(set().union(*[w.keys() for w in wa])) if wa else []
    if not names:
        g("idle-static", "INCONCLUSIVE", "no watch step in the script")
        g("animation-parity", "INCONCLUSIVE", "no watch step in the script")
    else:
        static_bad, anim_bad, static_ev, anim_ev = [], [], [], []
        for n in names:
            a_changed = median([w[n]["watch_changed"] for w in wa if n in w])
            b_changed = median([w[n]["watch_changed"] for w in wb if n in w])
            b_presents = median([w[n].get("presents", w[n].get("frames", 0)) for w in wb if n in w])
            if a_changed is None or b_changed is None:
                continue
            if a_changed == 0:
                static_ev.append(f"{n}: A static, B presents {b_presents}")
                if b_presents and b_presents > 0:
                    static_bad.append(n)
            elif a_changed >= 10:
                anim_ev.append(f"{n}: A changed {a_changed}, B changed {b_changed}")
                if b_changed < a_changed / 2:
                    anim_bad.append(n)
        # n/a: the script's watch steps never show the reference in that state, which is a fact
        # about the editor, not missing evidence.
        g("idle-static", ("FAIL" if static_bad else "pass") if static_ev else "n/a",
          "; ".join(static_ev) or "A animates in every watch step")
        g("animation-parity", ("FAIL" if anim_bad else "pass") if anim_ev else "n/a",
          "; ".join(anim_ev) or "A is static in every watch step")

    ra = median([r.get("output_rms_db_editor_closed") for r in a_runs])
    rb = median([r.get("output_rms_db_editor_closed") for r in b_runs])
    over = max(ssum(r, lambda n: True, "blocks_over_budget") for r in b_runs)
    if ra is None or rb is None:
        g("audio-unchanged", "INCONCLUSIVE", "no editor-closed RMS")
    else:
        g("audio-unchanged", "pass" if abs(ra - rb) <= 0.05 and over == 0 else "FAIL",
          f"editor-closed RMS A {ra:.2f} dB, B {rb:.2f} dB; B blocks over budget (worst run) {over}")

    bad_state = sum(1 for r in b_runs if not r.get("state_ok"))
    g("state", "pass" if bad_state == 0 else "FAIL", f"B runs whose state did not round-trip: {bad_state}")
    return out


def verdict_of(rows, gate_rows):
    vs = [r["verdict"] for r in rows if r["verdict"] in ("pass", "FAIL", "INCONCLUSIVE")] + [g["verdict"] for g in gate_rows]
    if "FAIL" in vs:
        return 1
    if "INCONCLUSIVE" in vs:
        return 3
    return 0


def read_wav(path):
    data = Path(path).read_bytes()
    i = data.index(b"data") + 8
    n = (len(data) - i) // 4
    return struct.unpack(f"<{n}f", data[i:i + n * 4])


def run_probe(probe, args, bundle, scale, out_json, out_wav):
    cmd = [str(probe), "--format", args.format, "--plugin", bundle, "--scale", str(scale),
           "--out", str(out_json), "--wav", str(out_wav)]
    if args.script:
        cmd += ["--script", args.script]
    if args.instrument:
        cmd += ["--instrument"]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
    if r.returncode != 0 or not Path(out_json).exists():
        raise SystemExit(f"editor_ab: probe failed on {bundle}: rc={r.returncode}\n{r.stderr[-2000:]}")
    data = json.loads(Path(out_json).read_text())
    # The measured binary must be the bundle asked for: an AU loaded by path can otherwise resolve
    # to a registered copy with the same component ID and version.
    root = str(Path(bundle).resolve())
    imgs = [p for p in data.get("loaded_images", "").split("|") if any(x in p for x in (".clap/", ".component/", ".vst3/"))]
    foreign = [p for p in imgs if not str(Path(p).resolve()).startswith(root)]
    if not imgs or foreign:
        raise SystemExit(f"editor_ab: {bundle}: the probe did not measure this bundle; plug-in images: {imgs or 'none'}")
    return data


def report(label, meta, per_scale):
    lines = [f"# editor-ab: {label}", "",
             f"A (reference): `{meta['a']}`", f"B (candidate): `{meta['b']}`",
             f"Format {meta['format']}, {meta['runs']} runs per build per scale, interleaved. Editors run "
             "off-screen; fps-like counts are relative between A and B only (an off-screen window is "
             "not paced by a display). The first run of each build is the cold load.", ""]
    for scale, (rows, gate_rows) in per_scale.items():
        lines += [f"## {scale}x backing scale", "", "| metric | A median | B median | A/A floor | eps | verdict |",
                  "|---|---:|---:|---:|---:|---|"]
        for r in rows:
            fa = "n/a" if r["a"] is None else f"{r['a']:.3f}"
            fb = "n/a" if r["b"] is None else f"{r['b']:.3f}"
            lines.append(f"| {r['metric']} | {fa} | {fb} | {r['floor']:.3f} | {r['eps']:.2f} | {r['verdict']} |")
        lines += ["", "| gate | verdict | evidence |", "|---|---|---|"]
        lines += [f"| {g['gate']} | {g['verdict']} | {g['evidence']} |" for g in gate_rows]
        lines.append("")
    return "\n".join(lines) + "\n"


def evaluate(saved):
    per_scale, code = {}, 0
    for scale, runs in saved["runs"].items():
        rows, gate_rows = summarize(runs["a"], runs["b"]), gates(runs["a"], runs["b"])
        per_scale[scale] = (rows, gate_rows)
        code = max(code, verdict_of(rows, gate_rows), key=lambda c: {0: 0, 3: 1, 1: 2}[c])
    return per_scale, code


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--a")
    ap.add_argument("--b")
    ap.add_argument("--format", choices=["clap", "au", "vst3"])
    ap.add_argument("--script")
    ap.add_argument("--runs", type=int, default=10)
    ap.add_argument("--scales", default="1,2")
    ap.add_argument("--instrument", action="store_true")
    ap.add_argument("--out-dir", default="editor-ab-out")
    ap.add_argument("--label", default="editor-ab")
    ap.add_argument("--probe", default=None, help="pulp-editor-ab-probe (default: build/tools/editor-open/)")
    ap.add_argument("--evaluate", help="re-judge a saved LABEL-runs.json without running the probe")
    args = ap.parse_args(argv)

    if args.evaluate:
        saved = json.loads(Path(args.evaluate).read_text())
        per_scale, code = evaluate(saved)
        print(report(saved["meta"]["label"], saved["meta"], per_scale))
        return code
    if not (args.a and args.b and args.format):
        ap.error("--a, --b and --format are required unless --evaluate is given")
    if args.runs < 3:
        ap.error("--runs must be at least 3 (one cold run plus a warm floor)")
    probe = Path(args.probe) if args.probe else HERE.parent.parent / "build" / "tools" / "editor-open" / "pulp-editor-ab-probe"
    if not probe.exists():
        print(f"editor_ab: probe not found at {probe}; build target pulp-editor-ab-probe", file=sys.stderr)
        return 2
    out = Path(args.out_dir)
    out.mkdir(parents=True, exist_ok=True)
    scales = [s.strip() for s in args.scales.split(",") if s.strip()]
    saved = {"meta": {"label": args.label, "a": args.a, "b": args.b, "format": args.format, "runs": args.runs,
                      "script": args.script, "scales": scales}, "runs": {}}
    try:
        for scale in scales:
            runs = {"a": [], "b": []}
            for i in range(args.runs):
                for side, bundle in (("a", args.a), ("b", args.b)):
                    base = out / f"{args.label}-{scale}x-{side}-{i}"
                    runs[side].append(run_probe(probe, args, bundle, scale, f"{base}.json", f"{base}.wav"))
                    print(f"editor_ab: {args.label} {scale}x {side} {i + 1}/{args.runs}", file=sys.stderr)
            saved["runs"][scale] = runs
    except SystemExit as e:
        print(e, file=sys.stderr)
        return 2
    (out / f"{args.label}-runs.json").write_text(json.dumps(saved))
    per_scale, code = evaluate(saved)
    text = report(args.label, saved["meta"], per_scale)
    (out / f"{args.label}.md").write_text(text)
    print(text)
    return code


if __name__ == "__main__":
    sys.exit(main())
