#!/usr/bin/env python3
"""Performance capture of Pulp plug-ins loaded in REAPER, with an A/A noise floor.

One shared harness for "did this change make plug-in startup or the editor
cheaper or dearer?". It loads each plug-in in REAPER through the daw-smoke
`ReaperSession` (fresh portable profile, temp scan path, nothing installed),
muted with the transport stopped, and measures two things per launch:

* From the OS (`proc_pid_rusage`): REAPER's CPU time and resident memory over
  each step of a fixed scenario, an idle window with the editor up, and the
  bundle's size on disk.
* From a Perfetto trace of the plug-in process (only a PULP_TRACING=ON bundle
  writes one): per named slice, count and wall totals, split into the cold
  (first instance in a fresh process) and warm (second instance, same process)
  scenarios; frame metrics come from tools/scripts/trace_frame_cost.py.

Tracing is compiled out of a shipping bundle, so each build under test is a
PAIR: the traced (ON) bundle gives slices, the shipping (OFF) bundle of the
same SDK ref gives the CPU, memory and size numbers that matter. The pair is
refused when the two bundles name different SDK refs. The ON-vs-OFF difference
is reported as the observer effect.

    # A/A: the same pair run as both sides, interleaved. Gives the noise floor.
    reaper_perf_capture.py --build trace=build-trace/CLAP/PulpGain.clap,ship=build/CLAP/PulpGain.clap \\
        --runs 10 --out aa.json

    # Compare: flag only deltas above the baseline's noise floor.
    reaper_perf_capture.py --baseline trace=OLD_ON.clap,ship=OLD_OFF.clap \\
        --candidate trace=NEW_ON.clap,ship=NEW_OFF.clap --editor --runs 10 --out cmp.json

    reaper_perf_capture.py --build ... --dry-run          # validate + print the plan
    reaper_perf_capture.py --analyze-trace X.pftrace      # slice metrics of one trace

A bare bundle path (no `trace=`/`ship=`) is classified by its Perfetto symbol
count. Exit codes: 0 within noise (or improvement), 1 FAIL / regression /
quality change / usage error, 2 SKIP (no REAPER, not macOS, another REAPER
running), 3 INCONCLUSIVE. Anything requested but not measured, or measured on
one side only, is never 0. The comparison rule is in perf_metrics.compare.

Limits that are part of the contract, not bugs:
  * It measures only what the named slices cover; an uninstrumented cost is
    invisible to the slice metrics (the OS CPU/RSS numbers still see it).
  * Slice times are wall clock; the trace has no thread CPU time on macOS.
  * Wall timings (`*_wall_ms`) on a shared host are noise: reported, never
    decide. Decisions use counts, OS CPU time, memory, size and slice totals.
  * No param-to-pixel latency: trace macros are banned on the audio thread.
  * AU is not supported: an AU cannot be scanned from a temp path, and this
    tool never installs into ~/Library/Audio/Plug-Ins.

Audio etiquette: every launch is muted (master and tracks), the transport is
never started, each launch is hard-capped (60 s plus the idle window, at most
90 s), and REAPER is stopped in a `finally` on every exit path.
"""
from __future__ import annotations

import argparse
import ctypes
import datetime as _dt
import json
import math
import os
import platform
import plistlib
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(REPO / "tools" / "scripts"))
import perf_metrics as pm  # noqa: E402
import reaper_host_guard as guard  # noqa: E402

PERF_LUA = HERE / "perf_capture.lua"
FRAME_COST = REPO / "tools" / "scripts" / "trace_frame_cost.py"
EXIT_OK, EXIT_FAIL, EXIT_SKIP, EXIT_INCONCLUSIVE = 0, 1, 2, 3
BASE_LAUNCH_CAP = 60
MAX_IDLE_SECONDS = 30
SAMPLE_PERIOD = 0.1
TRACE_FLUSH_MARGIN = 4


def log(msg: str) -> None:
    print(f"[perf-capture] {msg}", file=sys.stderr, flush=True)


# ── OS process sampling (macOS proc_pid_rusage) ──────────────────────────────

class _RUsageV4(ctypes.Structure):
    # struct rusage_info_v4 (<sys/resource.h>): a 16-byte uuid then 35 uint64.
    _fields_ = [("uuid", ctypes.c_uint8 * 16)] + [(f"f{i}", ctypes.c_uint64) for i in range(35)]


class _Timebase(ctypes.Structure):
    _fields_ = [("numer", ctypes.c_uint32), ("denom", ctypes.c_uint32)]


class ProcessProbe:
    """CPU (user+sys), resident size and footprint of one pid, from the OS."""

    RUSAGE_INFO_V4 = 4

    def __init__(self) -> None:
        self.lib = ctypes.CDLL("/usr/lib/libproc.dylib")
        tb = _Timebase()
        ctypes.CDLL(None).mach_timebase_info(ctypes.byref(tb))
        self.ns_per_tick = tb.numer / tb.denom

    def read(self, pid: int) -> dict[str, float] | None:
        ru = _RUsageV4()
        if self.lib.proc_pid_rusage(pid, self.RUSAGE_INFO_V4, ctypes.byref(ru)) != 0:
            return None
        return {"cpu_ms": (ru.f0 + ru.f1) * self.ns_per_tick / 1e6,
                "user_ms": ru.f0 * self.ns_per_tick / 1e6,
                "sys_ms": ru.f1 * self.ns_per_tick / 1e6,
                "rss_mib": ru.f6 / 1048576.0, "footprint_mib": ru.f7 / 1048576.0,
                "lifetime_max_footprint_mib": ru.f28 / 1048576.0,
                "instructions": float(ru.f29)}


def parse_journal(text: str) -> list[tuple[str, dict[str, str]]]:
    events = []
    for line in text.splitlines():
        parts = line.split()
        if not parts:
            continue
        fields = dict(p.split("=", 1) for p in parts[1:] if "=" in p)
        events.append((parts[0], fields))
    return events


class Sampler(threading.Thread):
    """Samples the scripted REAPER every SAMPLE_PERIOD and tags each sample
    with the latest journal event, so scenario steps get OS numbers."""

    def __init__(self, probe: ProcessProbe, session, journal: Path):
        super().__init__(daemon=True)
        self.probe, self.session, self.journal = probe, session, journal
        self.samples: list[dict[str, Any]] = []
        self.phase_override: str | None = None
        self.stop_event = threading.Event()

    def phase(self) -> str:
        if self.phase_override:
            return self.phase_override
        try:
            events = parse_journal(self.journal.read_text(encoding="utf-8", errors="replace"))
        except OSError:
            return "startup"
        return events[-1][0] if events else "startup"

    def run(self) -> None:
        while not self.stop_event.is_set():
            proc = self.session.proc
            if proc is not None and proc.poll() is None:
                phase = self.phase()
                reading = self.probe.read(proc.pid)
                if reading is not None:
                    self.samples.append({"t": time.time(), "phase": phase, **reading})
            self.stop_event.wait(SAMPLE_PERIOD)

    def stop(self) -> None:
        self.stop_event.set()
        self.join(timeout=2)


def _mem(samples: list[dict[str, Any]]) -> dict[str, Any]:
    if not samples:
        return {"status": "unavailable", "reason": "no OS samples in this step"}
    rss = [s["rss_mib"] for s in samples]
    tail = rss[len(rss) // 2:] or rss
    return {"status": "ok", "samples": len(samples), "rss_peak_mib": round(max(rss), 3),
            "rss_steady_mib": round(statistics.median(tail), 3),
            "footprint_peak_mib": round(max(s["footprint_mib"] for s in samples), 3)}


def _segment(samples, phase: str) -> list[dict[str, Any]]:
    """Samples tagged with one journal step (steps are contiguous in time)."""
    return [s for s in samples if s["phase"] == phase]


def _cpu_window(samples, first: str, last: str, *, narrow: bool) -> dict[str, Any]:
    """CPU REAPER used from the last sample before step `first` began to the
    first (`narrow`) or last sample of step `last`, and how long that window
    was. Narrow is the API call itself plus at most one sample period, so
    REAPER's own idling (about 160 ms of CPU per second) barely enters it; the
    harness also reports it net of an empty REAPER's rate over the window."""
    before = None
    for s in samples:
        if s["phase"] in (first, last):
            break
        before = s
    seg = _segment(samples, last)
    if before is None or not seg:
        return {"cpu_ms": None, "span_s": None}
    end = seg[0] if narrow else seg[-1]
    return {"cpu_ms": round(end["cpu_ms"] - before["cpu_ms"], 3),
            "span_s": round(end["t"] - before["t"], 3) if "t" in end and "t" in before else None}


def scenario_metrics(samples, events, editor: bool) -> dict[str, Any]:
    """Per scenario (cold, warm): wall timings from REAPER's own journal (noisy),
    load and editor CPU from the OS, memory after load and after editor open."""
    fields = {name: f for name, f in events}
    out: dict[str, Any] = {}
    for scen in pm.SCENARIOS:
        loaded = fields.get(f"{scen}_loaded")
        if loaded is None:
            out[scen] = {"status": "missing", "reason": f"{scen} instance never loaded"}
            continue
        load = _cpu_window(samples, f"{scen}_loading", f"{scen}_loaded", narrow=True)
        block: dict[str, Any] = {
            "status": "ok",
            "instantiate_wall_ms": float(loaded["wall_ms"]),
            "load_cpu_ms": load["cpu_ms"], "load_span_s": load["span_s"],
            "after_load": _mem(_segment(samples, f"{scen}_loaded")),
        }
        shown = fields.get(f"{scen}_editor_shown")
        if editor and shown is not None:
            ed = _cpu_window(samples, f"{scen}_editor_opening", f"{scen}_editor_shown",
                             narrow=False)
            block["editor_open_wall_ms"] = float(shown["wall_ms"])
            block["editor_reported_open"] = shown.get("open") == "1"
            block["editor_cpu_ms"], block["editor_span_s"] = ed["cpu_ms"], ed["span_s"]
            block["after_editor"] = _mem(_segment(samples, f"{scen}_editor_shown"))
        out[scen] = block
    return out


def editor_state(requested: bool, locked: bool, opened: bool) -> tuple[bool, str]:
    """(measured, reason). A requested editor that could not be measured is
    INCONCLUSIVE, never zero and never a pass."""
    if not requested:
        return False, "editor not requested"
    if locked:
        return False, "display locked: the editor cannot draw, so its metrics are INCONCLUSIVE"
    if not opened:
        return False, "REAPER reports the editor did not open"
    return True, ""


def required_intervals(args) -> dict[str, list[str]]:
    """The intervals a launch must measure, `{scenario: [name]}`. Only the
    recipe's intervals (in each scenario it names) and the user's --interval
    entries (session-wide) are required; a default group interval that is not
    observed (no editor, a plain trace) is reported but never blocks."""
    out: dict[str, list[str]] = {}
    recipe = pm.GATE_RECIPES.get(getattr(args, "recipe", None) or "")
    if recipe:
        for scen in recipe.get("require_intervals", []):
            out.setdefault(scen, []).extend(recipe.get("intervals", {}))
    for item in getattr(args, "interval", None) or []:
        out.setdefault("session", []).append(item.partition(":")[0])
    return {scen: list(dict.fromkeys(names)) for scen, names in out.items()}


def pin_recipe_intervals(groups, recipe: dict[str, Any] | None) -> list[str]:
    """Check the recipe's pinned interval definitions against the loaded
    groups. Returns the --interval entries to add for pinned intervals the
    groups lack; raises ConfigError when a group file or --interval redefines
    one with different endpoints."""
    if not recipe:
        return []
    defined = {iv["name"]: (iv["start"], iv["end"])
               for g in groups.values() for iv in g.get("intervals", [])}
    missing: list[str] = []
    for name, pin in recipe.get("intervals", {}).items():
        want = (pin["start"], pin["end"])
        if name not in defined:
            missing.append(f"{name}:{want[0]}->{want[1]}")
        elif defined[name] != want:
            raise pm.ConfigError(
                f"the recipe pins interval {name!r} as {want[0]}->{want[1]}; the slice groups "
                f"define it as {defined[name][0]}->{defined[name][1]}")
    return missing


def interval_problems(trace: dict[str, Any]) -> tuple[list[str], list[str]]:
    """(unmatched, unmeasured) `scenario:name` lists for the trace's required
    intervals. A required interval whose scenario is unsplit or absent, or that
    is not observed, gated or unmatched, is not measured."""
    unmatched: list[str] = []
    unmeasured: list[str] = []
    scenarios = trace.get("scenarios", {})
    for scen, names in (trace.get("required_intervals") or {}).items():
        block = scenarios.get(scen) or {}
        for name in names:
            iv = (block.get("intervals") or {}).get(name) if block.get("status") == "ok" else None
            if iv is not None and iv.get("unmatched"):
                unmatched.append(f"{scen}:{name}")
            elif iv is None or iv.get("status") != "ok":
                why = block.get("status", "missing") if block.get("status") != "ok" else (
                    "absent" if iv is None else iv.get("status"))
                unmeasured.append(f"{scen}:{name} ({why})")
    return unmatched, unmeasured


def trace_measurement_status(trace: dict[str, Any]) -> str:
    """Return the shared status used by live classification and saved-trace CLI."""
    if trace.get("expectations", {}).get("status") == "fail":
        return "fail"
    if trace.get("integrity", {}).get("truncated"):
        return "inconclusive"
    if trace.get("expectations", {}).get("status") == "inconclusive":
        return "inconclusive"
    if any(interval_problems(trace)):
        return "inconclusive"
    return "ok"


def classify_run(run: dict[str, Any], *, editor_requested: bool) -> dict[str, Any]:
    """Set a launch's status from what it measured: `fail` beats
    `inconclusive` beats `ok`. Anything requested but not measured is
    inconclusive; an expected slice that is absent is a fail."""
    fail: list[str] = []
    inconclusive: list[str] = []
    editor = run.get("editor") or {}
    if editor_requested and editor.get("status") != "ok":
        inconclusive.append(f"editor requested but not measured: {editor.get('reason', '')}")
    idle = (run.get("process") or {}).get("idle") or {}
    if idle and idle.get("status") not in ("ok", None) and idle.get("window_s"):
        inconclusive.append(f"idle window {idle.get('status')}: {idle.get('reason', '')}")
    trace = run.get("trace")
    if run.get("kind") == "trace":
        if not trace or trace.get("status") != "ok":
            inconclusive.append(f"trace {(trace or {}).get('status', 'missing')}: "
                                f"{(trace or {}).get('reason', '')}")
        elif trace["integrity"]["truncated"]:
            inconclusive.append("trace ring wrapped; slice totals undercount")
        else:
            exp = trace["expectations"]
            if exp["status"] == "fail":
                fail.append("expected slices absent (an instrumentation gap, not a speedup): "
                            + ", ".join(exp["missing"]))
            elif exp["status"] == "inconclusive":
                inconclusive.append("expected slices could not be checked: "
                                    + ", ".join(exp["unverifiable"]))
            unmatched, unmeasured = interval_problems(trace)
            if unmatched:
                inconclusive.append("interval start(s) with no matching end, not measured: "
                                    + ", ".join(unmatched))
            if unmeasured:
                inconclusive.append("required interval not measured: " + ", ".join(unmeasured))
    missing = [s for s, b in (run.get("scenarios") or {}).items() if b.get("status") != "ok"]
    if missing:
        inconclusive.append("scenario steps missing: " + ", ".join(missing))
    run["reasons"] = list(dict.fromkeys(run.get("reasons", []) + fail + inconclusive))
    if fail or run.get("status") == "fail":
        run["status"] = "fail"
    elif inconclusive or run.get("status") == "inconclusive":
        run["status"] = "inconclusive"
    else:
        run["status"] = "ok"
    return run


# ── bundles ──────────────────────────────────────────────────────────────────

def bundle_format(path: Path) -> str | None:
    return {".clap": "clap", ".vst3": "vst3", ".component": "au"}.get(path.suffix.lower())


def bundle_executable(bundle: Path) -> Path | None:
    """The binary Info.plist's CFBundleExecutable names, else the only file in
    Contents/MacOS (None when that is ambiguous)."""
    macos = bundle / "Contents" / "MacOS"
    plist = bundle / "Contents" / "Info.plist"
    if plist.is_file():
        try:
            name = plistlib.loads(plist.read_bytes()).get("CFBundleExecutable")
        except Exception:  # noqa: BLE001 - an unreadable plist falls back to the directory
            name = None
        if name and (macos / name).is_file():
            return macos / name
    found = sorted(p for p in macos.iterdir() if p.is_file()) if macos.is_dir() else []
    return found[0] if len(found) == 1 else None


MACHO_MAGIC = {b"\xcf\xfa\xed\xfe", b"\xce\xfa\xed\xfe", b"\xca\xfe\xba\xbe",
               b"\xfe\xed\xfa\xcf", b"\xbe\xba\xfe\xca"}


def _is_macho(path: Path) -> bool:
    try:
        with open(path, "rb") as f:
            return f.read(4) in MACHO_MAGIC
    except OSError:
        return False


def _perfetto_count(binary: Path) -> int:
    """Perfetto symbols from `nm`; for a stripped binary, fall back to the
    `perfetto::` strings Perfetto's code always carries."""
    r = subprocess.run(["nm", "-U", str(binary)], capture_output=True, text=True,
                       encoding="utf-8", errors="replace", check=False)
    count = sum(1 for line in r.stdout.splitlines() if "perfetto" in line) if r.returncode == 0 else 0
    if count:
        return count
    return binary.read_bytes().count(b"perfetto::")


def tracing_symbols(bundle: Path) -> int | None:
    """Perfetto symbol count across the bundle's main binary and every Mach-O
    under Contents/Frameworks (thousands in a PULP_TRACING=ON build, 0 in a
    shipping one), or None when no Mach-O binary can be found."""
    binaries = []
    exe = bundle_executable(bundle)
    if exe is not None and _is_macho(exe):
        binaries.append(exe)
    frameworks = bundle / "Contents" / "Frameworks"
    if frameworks.is_dir():
        for root, _dirs, names in os.walk(frameworks, followlinks=False):
            for name in names:
                p = Path(root) / name
                if not p.is_symlink() and _is_macho(p):
                    binaries.append(p)
    if not binaries:
        return None
    return sum(_perfetto_count(b) for b in binaries)


def bundle_facts(bundle: Path) -> dict[str, Any]:
    total = files = 0
    for root, _dirs, names in os.walk(bundle, followlinks=False):
        for name in names:
            p = Path(root) / name
            if not p.is_symlink():
                total += p.stat().st_size
                files += 1
    info_path = bundle / "Contents" / "Resources" / "pulp-build-info.json"
    info = None
    if info_path.is_file():
        try:
            info = json.loads(info_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            info = None
    name = None
    if isinstance(info, dict):
        name = (info.get("product") or {}).get("name")
    plist = bundle / "Contents" / "Info.plist"
    if name is None and plist.is_file():
        try:
            name = plistlib.loads(plist.read_bytes()).get("CFBundleName")
        except Exception:  # noqa: BLE001 - a plist we cannot read just has no name
            name = None
    return {"name": bundle.name, "path": str(bundle), "format": bundle_format(bundle),
            "bytes": total, "files": files, "plugin_name": name or bundle.stem,
            "sdk_ref": pm.bundle_sdk_ref(info), "tracing_symbols": tracing_symbols(bundle)}


def parse_build_spec(spec: str) -> dict[str, Path]:
    """`trace=P,ship=P`, `P,P` or `P`: bare paths are classified by symbols."""
    out: dict[str, Path] = {}
    for part in [p for p in spec.split(",") if p]:
        key, sep, value = part.partition("=")
        if sep and key in ("trace", "ship"):
            path = Path(os.path.expanduser(value))
        else:
            key, path = "", Path(os.path.expanduser(part))
        if not path.exists():
            raise pm.ConfigError(f"bundle does not exist: {path}")
        path = path.resolve()
        symbols = tracing_symbols(path)
        detected = "trace" if symbols else "ship"
        if key and symbols is not None and key != detected:
            raise pm.ConfigError(f"{path} was given as {key}= but carries "
                                 f"{symbols} Perfetto symbols (it is a {detected} bundle)")
        key = key or detected
        if key in out:
            raise pm.ConfigError(f"two {key} bundles in one build spec: {out[key]} and {path}")
        out[key] = path
    if not out:
        raise pm.ConfigError("empty build spec")
    return out


def verify_pair(facts: dict[str, dict[str, Any]], allow_unverified: bool) -> list[str]:
    """Reasons a build's bundles cannot be measured together (empty = fine)."""
    problems = []
    for kind, f in facts.items():
        if f["format"] not in ("clap", "vst3"):
            problems.append(f"{f['name']}: only .clap and .vst3 are supported (an AU cannot be "
                            "scanned from a temp path and this tool never installs)")
    if "trace" in facts and "ship" in facts:
        ok, why = pm.sdk_refs_match(facts["trace"]["sdk_ref"], facts["ship"]["sdk_ref"])
        if not ok and not (allow_unverified and "unverifiable" in why):
            problems.append(f"refusing the ON/OFF pair: {why}")
        if facts["trace"]["plugin_name"] != facts["ship"]["plugin_name"]:
            problems.append("the traced and shipping bundles are different plug-ins: "
                            f"{facts['trace']['plugin_name']} vs {facts['ship']['plugin_name']}")
    return problems


# ── host facts ───────────────────────────────────────────────────────────────

def host_load() -> list[float] | None:
    r = subprocess.run(["uptime"], capture_output=True, text=True, encoding="utf-8", check=False)
    return pm.parse_uptime(r.stdout)


def console_locked(runner=subprocess.run) -> bool:
    """True when the login window covers the console (fails closed)."""
    out = runner(["ioreg", "-n", "Root", "-d1", "-a"], capture_output=True, check=False).stdout
    try:
        doc = plistlib.loads(out if isinstance(out, bytes) else out.encode())
    except Exception:  # noqa: BLE001 - unknown is treated as locked
        return True
    return bool(doc.get("IOConsoleLocked", True)) if isinstance(doc, dict) else True


def resolve_processor(explicit: str) -> list[str] | None:
    from trace_frame_cost import resolve_processor as _resolve  # noqa: E402
    from script_argv import argv_for  # noqa: E402
    found = _resolve(explicit)
    return argv_for(found) if found else None


# ── trace analysis ───────────────────────────────────────────────────────────

def frame_metrics(trace: Path, span: str, processor: str) -> dict[str, Any]:
    """Frame metrics from tools/scripts/trace_frame_cost.py (not re-derived)."""
    argv = [sys.executable, str(FRAME_COST), "--trace", str(trace), "--frame", span, "--json"]
    if processor:
        argv += ["--processor", processor]
    r = subprocess.run(argv, capture_output=True, text=True, encoding="utf-8", timeout=180, check=False)
    if r.returncode == 2:
        return {"status": "not_observed", "frame_span": span, "reason": r.stderr.strip()[-300:]}
    try:
        summary = json.loads(r.stdout)["summary"]
    except (ValueError, KeyError):
        return {"status": "error", "frame_span": span, "reason": r.stderr.strip()[-300:]}
    block = summary.get("all") or next(iter(summary.values()))
    return {"status": "ok", "frame_span": span, "source": "tools/scripts/trace_frame_cost.py",
            **block}


def analyze_trace(trace: Path, groups, expectations, *, processor: list[str],
                  editor_measured: bool, editor_reason: str, frame_span: str,
                  processor_path: str = "",
                  required: dict[str, list[str]] | None = None) -> dict[str, Any]:
    if not trace.is_file() or trace.stat().st_size == 0:
        return {"status": "missing", "reason": "no trace was written: the bundle is not a "
                "PULP_TRACING=ON build, or the capture never flushed"}
    try:
        out = pm.run_trace_processor(processor, trace, pm.build_query(groups))
        slices, counters, stats = pm.parse_rows(out)
    except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as exc:
        return {"status": "error", "reason": str(exc)}
    result = pm.aggregate_trace(groups, slices, counters, stats, editor_measured=editor_measured,
                                editor_reason=editor_reason, expectations=expectations)
    result.update(status="ok", bytes=trace.stat().st_size, required_intervals=required or {})
    result["frames"] = (frame_metrics(trace, frame_span, processor_path) if editor_measured else
                        {"status": "inconclusive", "reason": editor_reason or "editor not measured"})
    return result


# ── one REAPER launch ────────────────────────────────────────────────────────

class LaunchConfig:
    def __init__(self, args: argparse.Namespace, groups, processor: list[str] | None):
        self.args = args
        self.groups = groups
        self.processor = processor
        self.editor = bool(args.editor)
        self.idle = args.idle_seconds
        self.settle = args.settle_seconds
        self.cap = BASE_LAUNCH_CAP + self.idle
        steps = 2 + (3 if self.editor else 0)
        self.scenario_seconds = steps * self.settle
        # Seconds from the first instance's attach until the trace auto-flushes:
        # the whole scenario, the 2 s status poll, the editor settle and the idle
        # window. It flushes after the idle window so the flush is not inside it.
        self.trace_seconds = int(self.scenario_seconds + 2 + self.settle + self.idle
                                 + TRACE_FLUSH_MARGIN)


def _ns(cfg: LaunchConfig, bundle: Path | None, fmt: str, name: str, timeout: int):
    return argparse.Namespace(plugin_path=str(bundle or ""), plugin_name=name, format=fmt,
                              timeout=timeout, stall_seconds=cfg.args.stall_seconds,
                              scan_seconds=0)


def _write_empty_profile(session) -> None:
    """The isolated profile with an empty scan directory: REAPER, no plug-in."""
    real_dir = Path(os.path.expanduser("~/Library/Application Support/REAPER"))
    for extra in ("reaper-license.rk", "reaper-license.txt"):
        src = real_dir / extra
        if src.exists():
            shutil.copy2(src, session.portable / extra)
    base = ""
    if (real_dir / "reaper.ini").exists():
        base = (real_dir / "reaper.ini").read_text(encoding="utf-8", errors="replace")
    (session.portable / "reaper.ini").write_text(
        guard.isolated_ini_text(base, session.scan_dir, platform.machine(), {}), encoding="utf-8")


def _wait_status(session, status: Path, deadline: float) -> int | None:
    while time.time() < deadline:
        time.sleep(0.5)
        if status.exists() and status.read_text(encoding="utf-8").startswith("FX_SHOWN"):
            return None
        blocked = session.stall_reason(session.proc, status)
        if blocked:
            log(f"{blocked} — INCONCLUSIVE")
            return EXIT_INCONCLUSIVE
    return EXIT_INCONCLUSIVE


def _drive_launch(reaper: Path, cfg: LaunchConfig, *, kind: str, label: str, rnd: int,
                  bundle: Path | None, facts: dict[str, Any] | None,
                  keep_dir: Path) -> dict[str, Any]:
    """One REAPER launch of one bundle (or none, for `empty`), bounded by the
    cap and torn down in `finally`. A traced launch's capture is copied into
    `keep_dir` before teardown."""
    import reaper_smoke as rs  # noqa: E402 - pulls in REAPER plumbing only when launching

    fmt = facts["format"] if facts else "vst3"
    name = cfg.args.plugin_name or (facts["plugin_name"] if facts else "")
    run: dict[str, Any] = {"kind": kind, "label": label, "round": rnd, "status": "ok",
                           "reasons": [], "host_load": {"before": host_load()},
                           "launch_cap_s": cfg.cap}
    if facts:
        run["bundle"] = {k: facts[k] for k in ("name", "path", "bytes", "files", "sdk_ref")}
    fx_wait = max(10, cfg.cap - cfg.idle - cfg.settle - TRACE_FLUSH_MARGIN - 2)
    session = rs.ReaperSession(reaper, _ns(cfg, bundle, fmt, name, fx_wait))
    status = session.portable / "status.txt"
    journal = session.portable / "journal.txt"
    trace_path = session.portable / "capture.pftrace"
    probe = ProcessProbe()
    sampler = Sampler(probe, session, journal)
    env = rs._common_env(session.args, status)
    env.update(PULP_PERF_JOURNAL=str(journal), PULP_PERF_SETTLE=str(cfg.settle),
               PULP_PERF_OPEN_EDITOR="1" if cfg.editor and kind != "empty" else "0",
               PULP_PERF_EMPTY="1" if kind == "empty" else "0")
    for key in ("PULP_TRACE_PATH", "PULP_TRACE_SECONDS"):
        env.pop(key, None)

    def arm_trace() -> None:
        # Only the scripted launch traces; the pre-warm scan must not.
        if kind == "trace":
            env["PULP_TRACE_PATH"] = str(trace_path)
            env["PULP_TRACE_SECONDS"] = str(cfg.trace_seconds)

    editor_measured, editor_reason = False, "editor not requested"
    try:
        sampler.start()
        launched = time.time()
        if kind == "empty":
            _write_empty_profile(session)
            ini = session.portable / "reaper.ini"
            with open(session.reaper_out, "w", encoding="utf-8") as out:
                session.proc = subprocess.Popen(guard.launch_argv(reaper, ini, str(PERF_LUA)),
                                                stdout=out, stderr=subprocess.STDOUT, env=env)
            session.launch_times[session.proc.pid] = launched
            code = _wait_status(session, status, launched + fx_wait)
        else:
            placed = session.place_plugin()
            if placed is not None:
                run.update(status="inconclusive", reasons=["could not place the bundle"])
                return run
            code = session.run_until_fx_shown(env, status, script=PERF_LUA,
                                              before_scripted=arm_trace)
            if session.proc is not None:
                launched = session.launch_times.get(session.proc.pid, launched)
        if code is not None:
            run.update(status="inconclusive",
                       reasons=["REAPER did not reach the end of the scenario"])
            return run
        deadline = launched + cfg.cap
        if cfg.editor and kind != "empty":
            events = dict(parse_journal(journal.read_text(encoding="utf-8", errors="replace")))
            opened = all(events.get(f"{s}_editor_shown", {}).get("open") == "1"
                         for s in pm.SCENARIOS)
            editor_measured, editor_reason = editor_state(True, console_locked(), opened)
        # Idle window: editor up (when requested), no playback.
        time.sleep(cfg.settle)
        sampler.phase_override = "idle"
        start = probe.read(session.proc.pid)
        idle_end = time.time() + cfg.idle
        cut_short = idle_end > deadline
        time.sleep(max(0.0, min(idle_end, deadline) - time.time()))
        end = probe.read(session.proc.pid)
        overlap = trace_path.exists()
        idle: dict[str, Any] = {"window_s": cfg.idle, "editor_open": editor_measured}
        if start and end and cfg.idle > 0:
            idle.update(status="inconclusive" if overlap else "ok",
                        cpu_ms=round(end["cpu_ms"] - start["cpu_ms"], 3),
                        user_ms=round(end["user_ms"] - start["user_ms"], 3),
                        sys_ms=round(end["sys_ms"] - start["sys_ms"], 3),
                        instructions=end["instructions"] - start["instructions"],
                        rss_steady_mib=_mem([s for s in sampler.samples
                                             if s["phase"] == "idle"]).get("rss_steady_mib"))
            if overlap:
                idle["reason"] = "the trace flushed inside the idle window"
            if cut_short:
                idle.update(status="inconclusive",
                            reason="the launch cap cut the idle window short")
        else:
            idle.update(status="unavailable", reason="no idle window or no OS reading")
        if cfg.editor and kind != "empty" and not editor_measured:
            idle.update(status="inconclusive", reason=editor_reason)
        if kind == "trace":
            while time.time() < deadline:
                if trace_path.exists():
                    size = trace_path.stat().st_size
                    time.sleep(1.0)
                    if size and trace_path.stat().st_size == size:
                        break
                else:
                    time.sleep(0.5)
        final = probe.read(session.proc.pid)
        sampler.stop()
        events = parse_journal(journal.read_text(encoding="utf-8", errors="replace")) if journal.exists() else []
        run["scenarios"] = (scenario_metrics(sampler.samples, events, cfg.editor)
                            if kind != "empty" else {})
        run["process"] = {"idle": idle, "samples": len(sampler.samples),
                          "lifetime_max_footprint_mib":
                              round(final["lifetime_max_footprint_mib"], 3) if final else None}
        if kind == "empty":
            run["process"]["after_start"] = _mem([s for s in sampler.samples
                                                  if s["phase"] == "empty_ready"])
        run["editor"] = {"requested": cfg.editor and kind != "empty",
                         "status": ("ok" if editor_measured else
                                    ("inconclusive" if cfg.editor and kind != "empty"
                                     else "not_requested")),
                         "reason": editor_reason}
        run["wall_ms_noisy"] = {f"{s}.instantiate": run["scenarios"].get(s, {}).get(
            "instantiate_wall_ms") for s in pm.SCENARIOS} if kind != "empty" else {}
        if kind == "trace" and trace_path.exists():
            # Copy out before teardown; it is analyzed after REAPER is gone.
            shutil.copy2(trace_path, keep_dir / "capture.pftrace")
        return run
    finally:
        sampler.stop()
        session.cleanup()
        run["host_load"]["after"] = host_load()


def run_launch(reaper: Path, cfg: LaunchConfig, *, kind: str, label: str, rnd: int,
               bundle: Path | None, facts: dict[str, Any] | None,
               expectations: dict[str, list[str]] | None) -> dict[str, Any]:
    """One REAPER launch, torn down, then its trace analyzed and its status set."""
    keep_dir = Path(tempfile.mkdtemp(prefix="pulp-perf-capture-trace-"))
    try:
        run = _drive_launch(reaper, cfg, kind=kind, label=label, rnd=rnd, bundle=bundle,
                            facts=facts, keep_dir=keep_dir)
        if kind == "trace" and "editor" in run:
            copied = keep_dir / "capture.pftrace"
            editor = run["editor"]
            run["trace"] = analyze_trace(
                copied, cfg.groups, expectations, processor=cfg.processor or [],
                editor_measured=editor["status"] == "ok", editor_reason=editor["reason"],
                frame_span=cfg.args.frame_span, processor_path=cfg.args.processor or "",
                required=required_intervals(cfg.args))
            if cfg.args.keep_traces and copied.exists():
                dst = Path(cfg.args.keep_traces) / f"{label}-r{rnd}.pftrace"
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(copied, dst)
                run["trace"]["kept_as"] = str(dst)
        if "editor" in run:
            classify_run(run, editor_requested=cfg.editor and kind != "empty")
        return run
    finally:
        shutil.rmtree(keep_dir, ignore_errors=True)


# ── orchestration ────────────────────────────────────────────────────────────

def build_parser() -> argparse.ArgumentParser:
    ap = _Parser(
        prog="reaper_perf_capture.py",
        description="Measure Pulp plug-in startup and editor cost in REAPER, with an A/A "
                    "noise floor. See the module docstring for the full contract.")
    src = ap.add_argument_group("what to measure")
    src.add_argument("--build", metavar="SPEC",
                     help="A/A mode: one build, 'trace=ON_BUNDLE,ship=OFF_BUNDLE' (or bare "
                          "paths, classified by Perfetto symbols). Runs it as both sides.")
    src.add_argument("--trace-bundle", help="A/A mode: the PULP_TRACING=ON bundle.")
    src.add_argument("--ship-bundle", help="A/A mode: the shipping (OFF) bundle, same SDK ref.")
    src.add_argument("--baseline", metavar="SPEC", help="Compare mode: the baseline build.")
    src.add_argument("--candidate", metavar="SPEC", help="Compare mode: the candidate build.")
    src.add_argument("--analyze-trace", metavar="PFTRACE",
                     help="Only extract slice metrics from an existing trace; no REAPER.")
    src.add_argument("--plugin-name", default="",
                     help="FX name as REAPER lists it (default: from pulp-build-info.json).")
    run = ap.add_argument_group("how")
    run.add_argument("--runs", type=int, default=10,
                     help="Rounds per build (default 10, what a gate needs; counts need 3 "
                          "and timing, memory and size 5, else INCONCLUSIVE).")
    run.add_argument("--editor", action="store_true",
                     help="Open the editor in both scenarios (INCONCLUSIVE if the display is locked).")
    run.add_argument("--idle-seconds", type=int, default=MAX_IDLE_SECONDS,
                     help=f"Idle CPU window after the scenario (0-{MAX_IDLE_SECONDS}, default "
                          f"{MAX_IDLE_SECONDS}). The per-launch cap is {BASE_LAUNCH_CAP} s plus "
                          "this window.")
    run.add_argument("--settle-seconds", type=int, default=2,
                     help="Settle time after each scenario step (default 2).")
    run.add_argument("--no-empty-baseline", action="store_true",
                     help="Skip the REAPER-with-no-plug-in launch each round.")
    run.add_argument("--stall-seconds", type=int, default=30)
    run.add_argument("--wait-for-host", type=int, default=0,
                     help="Seconds to wait for another REAPER to exit before SKIP.")
    run.add_argument("--reaper-bin", help="Exact REAPER executable.")
    run.add_argument("--dry-run", action="store_true",
                     help="Validate the bundles and print the plan; launch nothing.")
    met = ap.add_argument_group("metrics")
    met.add_argument("--slice-groups", help="JSON file replacing the default slice groups.")
    met.add_argument("--add-slice", action="append", default=[], metavar="GROUP:NAME",
                     help="Add a slice (or GROUP:counter=NAME) to a group. Repeatable.")
    met.add_argument("--expect", action="append", default=[], metavar="NAME",
                     help="A slice that must appear in the traced run, else FAIL. Repeatable.")
    met.add_argument("--expect-file", help="JSON {cold:[...], warm:[...], session:[...]}.")
    met.add_argument("--no-default-expect", action="store_true",
                     help="Do not expect the format's lifecycle slices by default.")
    met.add_argument("--interval", action="append", default=[], metavar="NAME:START->END",
                     help="An instant-pair interval: from each START instant event to the "
                          "first END after it, per scenario, compared like any timing. A "
                          "start with no end is not measured (inconclusive). Repeatable.")
    met.add_argument("--repaint-slice", default="",
                     help="The repaint slice the editor quality check reads (default "
                          "view_repaint_request, or the recipe's). It is always protected.")
    met.add_argument("--frame-span", default="plugin_editor_frame",
                     help="Frame span for trace_frame_cost.py (default plugin_editor_frame).")
    met.add_argument("--floor-multiplier", type=float, default=1.0)
    met.add_argument("--min-runs", type=int, default=pm.MIN_RUNS,
                     help="Runs each side needs before a non-count metric is compared "
                          "(default 5; the gate uses 10). Counts need 3.")
    met.add_argument("--alpha", type=float, default=0.05,
                     help="Family-wise false-flag rate per test family after the Holm "
                          "correction (default 0.05; the gate recipe uses 0.01).")
    met.add_argument("--allow-presence-change", action="append", default=[], metavar="GLOB",
                     help="Slice-count metrics allowed to appear or vanish (reported only).")
    met.add_argument("--recipe", choices=sorted(pm.GATE_RECIPES),
                     help="A pinned gate recipe: sets --alpha, --decide, --editor and the "
                          "allowed presence changes, and records them in the JSON. "
                          "row10-editor-ab is the Pulp-UI vs Vellum-UI editor A/B.")
    met.add_argument("--decide", action="append", default=[], metavar="GLOB",
                     help="Only metrics matching these globs decide the verdict (others are "
                          "reported). Repeatable; default every non-wall metric.")
    met.add_argument("--processor", default="", help="trace_processor_shell path.")
    met.add_argument("--allow-unverified-sdk-ref", action="store_true",
                     help="Accept an ON/OFF pair whose bundles carry no SDK ref at all "
                          "(differing refs are always refused).")
    out = ap.add_argument_group("output")
    out.add_argument("--out", default="", help="Write the JSON here (default: stdout).")
    out.add_argument("--keep-traces", default="", help="Copy each .pftrace into this directory.")
    out.add_argument("--bench-sections-dir", default="",
                     help="Also write per-build pulp-bench-sections/1 files for bench_diff.py.")
    return ap


def resolve_builds(args, ap) -> tuple[str, dict[str, dict[str, Path]]]:
    if args.baseline or args.candidate:
        if not (args.baseline and args.candidate):
            ap.error("compare mode needs both --baseline and --candidate")
        if args.build or args.trace_bundle or args.ship_bundle:
            ap.error("--build/--trace-bundle/--ship-bundle are A/A mode; do not mix with compare")
        return "compare", {"baseline": parse_build_spec(args.baseline),
                           "candidate": parse_build_spec(args.candidate)}
    spec = args.build or ",".join(
        p for p in (f"trace={args.trace_bundle}" if args.trace_bundle else "",
                    f"ship={args.ship_bundle}" if args.ship_bundle else "") if p)
    if not spec:
        ap.error("give --build (A/A), --baseline/--candidate (compare), or --analyze-trace")
    return "aa", {"A": parse_build_spec(spec)}


def plan(mode: str, labels: list[str], kinds: dict[str, list[str]], runs: int,
         empty: bool) -> list[tuple[int, str, str]]:
    """Interleaved schedule: each round alternates which build goes first
    (ABBA across rounds), runs each build's bundles back to back, then the
    empty-REAPER baseline."""
    order: list[tuple[int, str, str]] = []
    for rnd in range(runs):
        seq = labels if rnd % 2 == 0 else list(reversed(labels))
        for label in seq:
            k = kinds[label] if rnd % 2 == 0 else list(reversed(kinds[label]))
            order.extend((rnd, label, kind) for kind in k)
        if empty:
            order.append((rnd, "empty", "empty"))
    return order


def aa_flag_limit(trials: int, alpha: float) -> int:
    """The 99th percentile of Binomial(trials, alpha): more false flags than
    this in an A/A means the instrument is noisier than its floor claims."""
    total, k = 0.0, 0
    while k <= trials:
        total += math.comb(trials, k) * alpha ** k * (1 - alpha) ** (trials - k)
        if total >= 0.99:
            return k
        k += 1
    return trials


def decide_verdict(mode: str, runs: list[dict[str, Any]], comparison: dict[str, Any],
                   quality: dict[str, Any], reaper_left: list[int]) -> str:
    """One verdict. Order: fail, quality_changed, regression, inconclusive,
    changed, within_noise. Anything requested but not measured, measured on
    one side only, or measured too few times is inconclusive, never a pass.
    In A/A mode flags are false positives by definition: more than the
    binomial 99th percentile for alpha is `aa_noisy` (inconclusive)."""
    if any(r["status"] == "fail" for r in runs) or comparison["verdict"] == "fail":
        return "fail"
    if quality.get("ok") is False:
        return "quality_changed"
    inconclusive = (any(r["status"] == "inconclusive" for r in runs) or reaper_left
                    or quality.get("ok") is None or comparison["one_sided"]
                    or comparison["insufficient_runs"]
                    or comparison["verdict"] == "inconclusive"
                    or comparison.get("missing_decide"))
    if mode == "aa":
        # Uncorrected p-value flags are the A/A false-positive count; a count
        # that moved between identical builds means the scenario is not
        # repeatable. Either beyond chance is `aa_noisy`.
        count_flags = [m for m in comparison["flagged"]
                       if comparison["metrics"][m].get("unit") == "count"]
        limit = aa_flag_limit(comparison.get("p_valued_metrics", 0), comparison["alpha"])
        if count_flags or len(comparison.get("flagged_raw", [])) > limit:
            return "aa_noisy"
        return "inconclusive" if inconclusive else "within_noise"
    if comparison["regressions"]:
        return "regression"
    if inconclusive:
        return "inconclusive"
    return comparison["verdict"]


def apply_empty_rate(runs: list[dict[str, Any]]) -> float | None:
    """Subtract an empty REAPER's CPU rate from each step's CPU window, so a
    load or editor-open number is what the plug-in added. Returns the rate
    (ms of CPU per second) or None without an empty baseline."""
    rates = [r["process"]["idle"]["cpu_ms"] / r["process"]["idle"]["window_s"]
             for r in runs if r["kind"] == "empty"
             and (r.get("process") or {}).get("idle", {}).get("status") == "ok"
             and r["process"]["idle"].get("window_s")]
    if not rates:
        return None
    rate = statistics.median(rates)
    for r in runs:
        for block in (r.get("scenarios") or {}).values():
            for key in ("load", "editor"):
                cpu, span = block.get(f"{key}_cpu_ms"), block.get(f"{key}_span_s")
                if cpu is not None and span is not None:
                    block[f"{key}_cpu_net_ms"] = round(cpu - rate * span, 3)
    return rate


def assemble(mode: str, args, groups, facts, runs: list[dict[str, Any]],
             labels: list[str], running_pids=None,
             expectations: dict[str, dict[str, list[str]]] | None = None) -> dict[str, Any]:
    by_label: dict[str, list[dict[str, Any]]] = {}
    empty_rate = apply_empty_rate(runs)
    for r in runs:
        by_label.setdefault(r["label"], []).append(r)
    rounds: dict[str, list[dict[str, float]]] = {}
    for label in labels:
        flats = []
        for rnd in range(args.runs):
            ship = next((r for r in by_label.get(label, []) if r["round"] == rnd
                         and r["kind"] == "ship"), None)
            trace = next((r for r in by_label.get(label, []) if r["round"] == rnd
                          and r["kind"] == "trace"), None)
            # One entry per round even when both launches failed, so A/A
            # pairs stay aligned round for round.
            flats.append(pm.flatten_round(ship, trace))
        rounds[label] = flats
    empty_runs = by_label.get("empty", [])
    empty_idle = [r["process"]["idle"]["cpu_ms"] for r in empty_runs
                  if r.get("process", {}).get("idle", {}).get("status") == "ok"]
    empty_rss = [r["process"]["idle"]["rss_steady_mib"] for r in empty_runs
                 if r.get("process", {}).get("idle", {}).get("rss_steady_mib") is not None]
    builds: dict[str, Any] = {}
    for label in labels:
        build_facts = facts["A" if mode == "aa" else label]
        net: dict[str, Any] = {}
        for kind in ("ship", "traced"):
            cpu = [r[f"{kind}.idle.cpu_ms"] for r in rounds[label] if f"{kind}.idle.cpu_ms" in r]
            rss = [r[f"{kind}.idle.rss_steady_mib"] for r in rounds[label]
                   if f"{kind}.idle.rss_steady_mib" in r]
            net[kind] = {
                "idle_cpu_ms": (statistics.median(cpu) - statistics.median(empty_idle))
                if cpu and empty_idle else None,
                "idle_rss_mib": (statistics.median(rss) - statistics.median(empty_rss))
                if rss and empty_rss else None}
        builds[label] = {"bundles": build_facts, "runs": by_label.get(label, []),
                         "observer_effect": pm.observer_effect(rounds[label], rounds[label]),
                         "net_of_empty_reaper": net}
    doc: dict[str, Any] = {
        "schema": pm.SCHEMA, "mode": mode,
        "created_utc": _dt.datetime.now(_dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "config": {"runs": args.runs, "editor": bool(args.editor),
                   "idle_seconds": args.idle_seconds, "settle_seconds": args.settle_seconds,
                   "launch_cap_s": BASE_LAUNCH_CAP + args.idle_seconds,
                   "empty_baseline": not args.no_empty_baseline, "frame_span": args.frame_span,
                   "floor_multiplier": args.floor_multiplier, "min_runs": args.min_runs,
                   "alpha": args.alpha, "decide": args.decide,
                   "allow_presence_change": args.allow_presence_change,
                   "slice_groups": groups,
                   "repaint_slice": args.repaint_slice,
                   "required_intervals": required_intervals(args),
                   "scenarios": {"cold": "first instance in a fresh REAPER process with a fresh "
                                         "profile (in-process JS bytecode and document caches "
                                         "empty)",
                                 "warm": "second instance in the same process while the first "
                                         "stays alive"}},
        "builds": builds,
        "empty_reaper": {"runs": empty_runs, "cpu_ms_per_s": empty_rate},
    }
    loads = [r["host_load"] for r in runs]
    doc["host"] = {"platform": f"{sys.platform}-{platform.machine()}",
                   "cpu_count": os.cpu_count(),
                   "load_before": loads[0]["before"] if loads else None,
                   "load_after": loads[-1].get("after") if loads else None,
                   "load_1m_max": max((l[k][0] for l in loads for k in ("before", "after")
                                       if l.get(k)), default=None)}
    busy = doc["host"]["load_1m_max"] is not None and (os.cpu_count() or 1) * 0.25 < \
        doc["host"]["load_1m_max"]
    doc["host"]["timing_trust"] = "low" if busy else "normal"
    notes = ["wall timings (*_wall_ms) are labelled noisy and never decide; decisions use "
             "counts, OS CPU time, memory, size and slice totals",
             "slice times are wall clock: the trace carries no thread CPU time on macOS",
             "no param-to-pixel latency is measured"]
    if busy:
        notes.append("host was busy (1-min load above a quarter of its cores): treat this run "
                      "as proving counts only; take timing floors from a quiet host")
    expected_slices = sorted({n for exp in (expectations or {}).values()
                              for names in exp.values() for n in names})
    comparison = pm.compare(rounds[labels[0]], rounds[labels[1]], mode=mode,
                            alpha=args.alpha, floor_multiplier=args.floor_multiplier,
                            min_runs=args.min_runs, decide=args.decide,
                            allow_presence_change=args.allow_presence_change,
                            expected_slices=expected_slices,
                            protected_slices=[args.frame_span, args.repaint_slice],
                            repaint_slice=args.repaint_slice,
                            timer_driven=lambda name: pm.is_timer_driven(groups, name))
    recipe = pm.GATE_RECIPES.get(getattr(args, "recipe", None) or "")
    doc["recipe"] = ({"name": args.recipe, **recipe,
                      "repaint_slice": args.repaint_slice,
                      "met": args.runs >= recipe["runs"] and args.alpha <= recipe["alpha"]}
                     if recipe else {"name": None,
                                     "note": "no pinned recipe; a gate should use --recipe"})
    if recipe and not doc["recipe"]["met"]:
        notes.append(f"the {args.recipe} recipe needs --runs {recipe['runs']}; this run is "
                     "not a gate result")
    doc["comparison"] = comparison
    doc["quality"] = pm.quality_report(groups, rounds, comparison,
                                       editor_requested=bool(args.editor),
                                       frame_span=args.frame_span,
                                       repaint_slice=args.repaint_slice,
                                       diagnostic_slices=(recipe or {}).get(
                                           "diagnostic_slices", []))
    inconclusive = [r for r in runs if r["status"] == "inconclusive"]
    if inconclusive:
        notes.append(f"{len(inconclusive)} launch(es) were INCONCLUSIVE; their metrics are absent "
                     "rather than zero")
    left = (running_pids or guard.running_reaper_pids)()
    doc["teardown"] = {"reaper_left_running": left}
    if left:
        notes.append("a REAPER process was still running after teardown")
    verdict = decide_verdict(mode, runs, comparison, doc["quality"], left)
    doc["verdict"] = verdict
    doc["notes"] = notes
    return pm.redact(doc)


def exit_code(verdict: str) -> int:
    """0 only for a verdict that measured everything it was asked to."""
    return {"within_noise": EXIT_OK, "changed": EXIT_OK, "regression": EXIT_FAIL,
            "fail": EXIT_FAIL, "quality_changed": EXIT_FAIL}.get(verdict, EXIT_INCONCLUSIVE)


class _Parser(argparse.ArgumentParser):
    """Usage errors exit 1 (FAIL), never 2, which means SKIP here."""

    def error(self, message: str):  # noqa: D401 - argparse override
        self.print_usage(sys.stderr)
        self.exit(EXIT_FAIL, f"{self.prog}: error: {message}\n")


def emit(doc: dict[str, Any], args) -> None:
    text = json.dumps(doc, indent=2, sort_keys=False)
    if args.out:
        Path(args.out).write_text(text + "\n", encoding="utf-8")
        log(f"wrote {args.out}")
    else:
        print(text)
    if doc.get("comparison") or doc.get("builds"):
        print(pm.human_summary(doc), file=sys.stderr)


def main(argv: list[str] | None = None) -> int:
    ap = build_parser()
    args = ap.parse_args(argv)
    if args.min_runs < pm.MIN_RUNS:
        log(f"warning: --min-runs {args.min_runs} is below {pm.MIN_RUNS}; timing, memory and "
            f"size metrics need {pm.MIN_RUNS} runs a side, so it is raised to {pm.MIN_RUNS}")
        args.min_runs = pm.MIN_RUNS
    if args.recipe:
        recipe = pm.GATE_RECIPES[args.recipe]
        args.alpha = recipe["alpha"]
        args.decide = list(recipe["decide"])
        args.editor = recipe["editor"]
        args.allow_presence_change = list(recipe["allow_presence_change"])
        args.expect = list(dict.fromkeys(list(args.expect) + list(recipe["expect"])))
        if not args.repaint_slice:
            args.repaint_slice = recipe["repaint_slice"]
        if args.runs < recipe["runs"]:
            log(f"note: the {args.recipe} recipe needs --runs {recipe['runs']}; with "
                f"--runs {args.runs} the result is recorded as not meeting it")
    args.repaint_slice = args.repaint_slice or pm.QUALITY_SLICES[0]
    try:
        groups = pm.load_groups(args.slice_groups, args.add_slice, args.interval)
        recipe_intervals = pin_recipe_intervals(groups, pm.GATE_RECIPES.get(args.recipe or ""))
        additions = list(args.add_slice)
        if pm.owner_of(groups, args.repaint_slice) is None:
            # The named repaint slice must be queried to be checked.
            additions.append(f"paint:{args.repaint_slice}")
        if recipe_intervals or additions != list(args.add_slice):
            groups = pm.load_groups(args.slice_groups, additions,
                                    list(args.interval) + recipe_intervals)
    except pm.ConfigError as exc:
        ap.error(str(exc))
    receipt = {"recipe": args.recipe or None, "repaint_slice": args.repaint_slice,
               "required_intervals": required_intervals(args)}

    if args.analyze_trace:
        processor = resolve_processor(args.processor)
        if not processor:
            log("trace_processor not found; run `pulp trace fetch` or set PULP_TRACE_PROCESSOR")
            return EXIT_SKIP
        try:
            exp = pm.load_expectations("", args.expect, args.expect_file, False, groups)
        except pm.ConfigError as exc:
            ap.error(str(exc))
        result = analyze_trace(Path(args.analyze_trace), groups, exp, processor=processor,
                               editor_measured=True, editor_reason="",
                               frame_span=args.frame_span, processor_path=args.processor,
                               required=receipt["required_intervals"])
        print(json.dumps(pm.redact({"schema": pm.SCHEMA, "mode": "analyze-trace",
                                    "config": receipt, "trace": result}), indent=2))
        if result["status"] != "ok":
            return EXIT_INCONCLUSIVE
        return {"fail": EXIT_FAIL, "inconclusive": EXIT_INCONCLUSIVE}.get(
            trace_measurement_status(result), EXIT_OK)

    if not 0 <= args.idle_seconds <= MAX_IDLE_SECONDS:
        ap.error(f"--idle-seconds must be 0..{MAX_IDLE_SECONDS} (the launch cap is "
                 f"{BASE_LAUNCH_CAP} s plus the window, at most 90 s)")
    if args.runs < 1:
        ap.error("--runs must be at least 1")
    try:
        mode, specs = resolve_builds(args, ap)
        facts = {label: {kind: bundle_facts(path) for kind, path in spec.items()}
                 for label, spec in specs.items()}
        problems = [f"{label}: {p}" for label, f in facts.items()
                    for p in verify_pair(f, args.allow_unverified_sdk_ref)]
        kinds_present = {label: sorted(spec) for label, spec in specs.items()}
        if mode == "compare" and kinds_present["baseline"] != kinds_present["candidate"]:
            problems.append("baseline and candidate must supply the same bundle kinds "
                            f"({kinds_present['baseline']} vs {kinds_present['candidate']})")
        fmts = {f["format"] for spec in facts.values() for f in spec.values()}
        expectations = {label: pm.load_expectations(
            facts[label]["trace"]["format"] if "trace" in facts[label] else "",
            args.expect, args.expect_file, not args.no_default_expect, groups)
            for label in facts}
    except pm.ConfigError as exc:
        log(f"configuration refused: {exc}")
        return EXIT_FAIL
    if problems:
        for p in problems:
            log(f"refused: {p}")
        return EXIT_FAIL
    labels = ["A", "A'"] if mode == "aa" else ["baseline", "candidate"]
    kinds = {label: [k for k in ("ship", "trace") if k in specs["A" if mode == "aa" else label]]
             for label in labels}
    schedule = plan(mode, labels, kinds, args.runs, not args.no_empty_baseline)
    cap = BASE_LAUNCH_CAP + args.idle_seconds
    if args.dry_run:
        print(json.dumps(pm.redact({
            "schema": pm.SCHEMA, "mode": mode, "dry_run": True, "formats": sorted(fmts),
            "config": receipt,
            "builds": facts, "expectations": expectations,
            "launch_cap_s": cap, "launches": len(schedule),
            "worst_case_minutes": round(len(schedule) * 2 * cap / 60, 1),
            "schedule": [{"round": r, "label": l, "kind": k} for r, l, k in schedule],
            "slice_groups": groups}), indent=2))
        return EXIT_OK

    if sys.platform != "darwin":
        log("the OS sampler uses macOS proc_pid_rusage — SKIP (not a PASS)")
        return EXIT_SKIP
    import reaper_smoke as rs  # noqa: E402
    reaper = rs.exact_reaper(args.reaper_bin) if args.reaper_bin else rs.find_reaper()
    if reaper is None:
        log("REAPER not found — SKIP (not a PASS)")
        return EXIT_SKIP
    processor = resolve_processor(args.processor)
    if any("trace" in spec for spec in specs.values()) and not processor:
        log("trace_processor not found; run `pulp trace fetch` or set PULP_TRACE_PROCESSOR")
        return EXIT_SKIP
    busy = rs.wait_for_free_host(args.wait_for_host)
    if busy:
        log(f"{busy} — SKIP (not a PASS)")
        return EXIT_SKIP

    cfg = LaunchConfig(args, groups, processor)
    log(f"heads up — launching REAPER {len(schedule)} times, muted with the transport "
        f"stopped, each launch capped at {cap} s (plus a pre-warm scan launch per plug-in run)")
    for sig in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, lambda *_: sys.exit(EXIT_INCONCLUSIVE))
    runs: list[dict[str, Any]] = []
    with guard.scoped_persistence_opt_out():
        for i, (rnd, label, kind) in enumerate(schedule, 1):
            src_label = "A" if mode == "aa" else label
            bundle = specs.get(src_label, {}).get(kind) if kind != "empty" else None
            log(f"[{i}/{len(schedule)}] round {rnd} {label} {kind}")
            run = run_launch(reaper, cfg, kind=kind, label=label, rnd=rnd, bundle=bundle,
                             facts=facts[src_label][kind] if bundle else None,
                             expectations=expectations.get(src_label))
            log(f"    -> {run['status']} {'; '.join(run['reasons'])}")
            runs.append(run)
    doc = assemble(mode, args, groups, facts, runs, labels, expectations=expectations)
    if args.bench_sections_dir:
        out_dir = Path(args.bench_sections_dir)
        out_dir.mkdir(parents=True, exist_ok=True)
        for label in labels:
            flats = [pm.flatten_round(
                next((r for r in runs if r["label"] == label and r["round"] == n
                      and r["kind"] == "ship"), None),
                next((r for r in runs if r["label"] == label and r["round"] == n
                      and r["kind"] == "trace"), None)) for n in range(args.runs)]
            safe = label.replace("'", "-prime")
            (out_dir / f"{safe}.bench.json").write_text(
                json.dumps(pm.bench_sections(f"REAPER perf capture: {label}", flats), indent=2), encoding="utf-8")
    emit(doc, args)
    return exit_code(doc["verdict"])


if __name__ == "__main__":
    sys.exit(main())
