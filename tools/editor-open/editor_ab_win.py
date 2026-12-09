"""Collect and judge paired HWND probe observations in one Windows job."""
import argparse
import hashlib
import json
import math
import os
import platform
import subprocess
import tempfile
import time
from contextlib import ExitStack, contextmanager
from decimal import Decimal
from fractions import Fraction
from pathlib import Path

from editor_ab import SCHEMA_VERSION, median, robust_spread

FIRST_CONTENT_VIA = "org.pulp.editor-ab-content/1"
CLOSE_STEPS = ("editor_close", "final_close")

# Absolute thresholds (ms or MiB). Event time also has a 10% relative threshold.
THRESHOLDS = {
    "editor_open_to_content_ms": 8.0,
    "reopen_to_content_ms": 8.0,
    "close_ms": 5.0,
    "main_ms_per_event": 0.2,
    "max_rss_mb": 16.0,
}
UNMEASURED = [
    "display present pacing and frame intervals",
    "GPU memory",
    "hardware GPU behavior on fallback adapters",
    "cross-monitor DPI changes",
    "audio and DAW behavior",
    "asynchronous paint time per input event",
]


def numeric(value):
    return type(value) in (int, float, Decimal) and math.isfinite(value) and value >= 0


def exact(value):
    # Bound the denominator before expanding a replay exponent into an integer.
    if isinstance(value, Decimal) and value and value.as_tuple().exponent < -4096:
        raise ValueError("observation exceeds 4096 decimal places")
    return Fraction(str(value)) if isinstance(value, float) else Fraction(value)


def receipt(observation):
    if not isinstance(observation, dict):
        raise ValueError("missing content observation")
    path = observation.get("path_receipt")
    if not isinstance(path, dict) or path.get("path_changed") is not False:
        raise ValueError("render path missing or changed within an editor session")
    keys = ("backend", "render_path", "adapter_name", "adapter_class")
    values = tuple(path.get(k) for k in keys)
    if not all(isinstance(v, str) and v.strip() for v in values):
        raise ValueError("incomplete renderer or adapter receipt")
    _, render_path, adapter, adapter_class = values
    if render_path == "cpu-raster":
        valid = adapter == adapter_class == "none"
    else:
        valid = (render_path == "gpu" and adapter != "none"
                 and adapter_class in ("warp", "hardware", "software"))
    if not valid:
        raise ValueError("inconsistent renderer and adapter receipt")
    geometry = tuple(observation.get(k) for k in ("width", "height", "dpi"))
    if not all(type(v) is int and v > 0 for v in geometry):
        raise ValueError("missing editor geometry or DPI")
    return values + geometry


def read_run(run):
    if run.get("platform") != "win32" or run.get("schema_version") != SCHEMA_VERSION:
        raise ValueError("incompatible Windows probe schema")
    if run.get("format") != "clap":
        raise ValueError("Windows probe format must be clap")
    architecture = run.get("architecture")
    if architecture not in ("x64", "arm64", "arm64ec"):
        raise ValueError("missing or unsupported probe architecture")
    clap_id = run.get("clap_id")
    if not isinstance(clap_id, str) or not clap_id.strip():
        raise ValueError("missing CLAP descriptor ID")
    if not numeric(run.get("editor_first_content_ms")):
        raise ValueError("initial open did not report content")
    reopens = run.get("reopens", [])
    if (len(reopens) != 1 or reopens[0].get("ok") is not True
            or not numeric(reopens[0].get("first_content_ms"))):
        raise ValueError("reopen did not report content")
    if run.get("first_content_via") != FIRST_CONTENT_VIA:
        raise ValueError("invalid initial open first-content provenance")
    if reopens[0].get("first_content_via") != FIRST_CONTENT_VIA:
        raise ValueError("invalid reopen first-content provenance")
    path = receipt(run)
    if receipt(reopens[0]) != path:
        raise ValueError("render path or geometry changed on reopen")

    steps = run.get("steps", [])
    events = [step for step in steps if step.get("name") == "mouse_move"]
    closes = [step for step in steps if step.get("name") in CLOSE_STEPS]
    if {step["name"] for step in closes} != set(CLOSE_STEPS) or len(closes) != len(CLOSE_STEPS):
        raise ValueError("missing editor close")
    if not all(numeric(step.get("close_ms")) for step in closes):
        raise ValueError("invalid close timing")
    if len(events) != 1 or events[0].get("events") != 32:
        raise ValueError("incomplete HWND interaction")
    samples = events[0].get("event_ms", [])
    total = events[0].get("event_ms_total")
    if len(samples) != 32 or not all(numeric(x) for x in samples) or not numeric(total):
        raise ValueError("invalid HWND event timings")
    total = exact(total)
    if abs(sum(map(exact, samples)) - total) > Fraction("0.002"):
        raise ValueError("invalid HWND event timings")
    if not numeric(run.get("max_rss_bytes")) or not run["max_rss_bytes"]:
        raise ValueError("missing peak working set")
    return path + (architecture, clap_id), {
        "editor_open_to_content_ms": exact(run["editor_first_content_ms"]),
        "reopen_to_content_ms": exact(reopens[0]["first_content_ms"]),
        **{step["name"]: exact(step["close_ms"]) for step in closes},
        "main_ms_per_event": total / len(samples),
        "max_rss_mb": exact(run["max_rss_bytes"]) / 1048576,
    }


def diagnostic(value):
    try:
        return float(value)
    except OverflowError:
        return None


def combined_verdict(rows):
    verdicts = {row["verdict"] for row in rows}
    return "FAIL" if "FAIL" in verdicts else "INSENSITIVE" if "INSENSITIVE" in verdicts else "pass"


def score(quiet, sample, metric, threshold):
    baseline = median([block["a"][sample] for block in quiet])
    if metric == "main_ms_per_event":
        threshold = max(threshold, baseline / 10)
    aa_deltas = [row["aa"][sample] - row["a"][sample] for row in quiet]
    aa_offset = median(aa_deltas)
    floor = robust_spread(aa_deltas)
    limit = max(threshold, 2 * floor)
    # Pair against both reference samples so a single fast reference
    # cannot create a positive defect detection.
    references = [max(row["a"][sample], row["aa"][sample]) for row in quiet]
    hits = sum(row[metric][sample] - reference >= limit
               for row, reference in zip(quiet, references) if metric in row)
    deltas = [row["b"][sample] - reference for row, reference in zip(quiet, references)]
    control_count = len(quiet)
    if (abs(aa_offset) > threshold or floor > threshold or floor > baseline
            or control_count < 10 or hits * 10 < control_count * 9):
        verdict = "INSENSITIVE"
    else:
        verdict = "pass" if all(delta < limit for delta in deltas) else "FAIL"
    return dict(
        verdict=verdict, baseline=diagnostic(baseline), paired_deltas=list(map(diagnostic, deltas)),
        aa_offset=diagnostic(aa_offset), aa_iqr=diagnostic(floor),
        threshold=diagnostic(threshold), regression_limit=diagnostic(limit),
        control_hits=hits, control_count=control_count,
    )


def evaluate(saved):
    """Refuse incomparable runs before applying per-metric sensitivity controls."""
    blocks = saved["blocks"]
    if len(blocks) < 5:
        raise ValueError("need at least five interleaved blocks")
    quiet = []
    paths = set()
    for block in blocks:
        times = [block[key] for key in ("calibration_before_ms", "calibration_after_ms")]
        if not all(numeric(t) and t > 0 for t in times):
            raise ValueError("invalid calibration")
        before, after = map(exact, times)
        if max(before, after) * 100 > min(before, after) * 105:
            continue
        runs = {arm: read_run(block[arm]) for arm in ("a", "aa", "b")}
        controls = block.get("controls", {})
        runs.update((metric, read_run(run)) for metric, run in controls.items() if metric in THRESHOLDS)
        paths.update(path for path, _ in runs.values())
        quiet.append({arm: values for arm, (_, values) in runs.items()})

    if len({path[-1] for path in paths}) > 1:
        raise ValueError("arms used different CLAP descriptor IDs")
    if len(paths) > 1:
        raise ValueError("arms used different render paths, adapters, geometry, or architectures")
    result = {
        "quiet_blocks": len(quiet),
        "total_blocks": len(blocks),
        "unmeasured": UNMEASURED,
        "metrics": {},
    }
    if paths:
        path = paths.pop()
        result["path_receipt"] = dict(zip(
            ("backend", "render_path", "adapter_name", "adapter_class",
             "width", "height", "dpi", "architecture", "clap_id"), path,
        ))
        result["scope"] = "fallback path measured" if path[3] in ("software", "warp") else "HWND smoke"
    if len(quiet) < 5 or len(quiet) / len(blocks) < 0.7:
        return result | {"verdict": "NOISY"}, 3

    for metric, absolute_threshold in THRESHOLDS.items():
        threshold = exact(absolute_threshold)
        if metric == "close_ms":
            phases = {step: score(quiet, step, metric, threshold) for step in CLOSE_STEPS}
            result["metrics"][metric] = dict(verdict=combined_verdict(phases.values()), phases=phases)
        else:
            result["metrics"][metric] = score(quiet, metric, metric, threshold)
    verdict = combined_verdict(result["metrics"].values())
    code = {"pass": 0, "FAIL": 1, "INSENSITIVE": 3}[verdict]
    return result | {"verdict": {0: "smoke pass", 1: "FAIL", 3: "INSENSITIVE"}[code]}, code


def calibration_ms():
    payload = bytes(1024 * 1024)
    start = time.perf_counter()
    for _ in range(128):
        hashlib.sha256(payload).digest()
    return (time.perf_counter() - start) * 1000


def open_pinned_input(path):
    import ctypes
    import msvcrt
    from ctypes import wintypes

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    create = kernel.CreateFileW
    create.argtypes = (wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                      wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE)
    create.restype = wintypes.HANDLE
    close = kernel.CloseHandle
    close.argtypes = (wintypes.HANDLE,)
    close.restype = wintypes.BOOL
    # FILE_SHARE_READ permits probe loads but denies writes and replacement,
    # including a writer that was already open before collection started.
    native = create(str(path), 0x80000000, 0x00000001, None, 3, 0x80, None)
    if native == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        descriptor = msvcrt.open_osfhandle(native, os.O_RDONLY | os.O_BINARY)
    except BaseException:
        close(native)
        raise
    try:
        return os.fdopen(descriptor, "rb")
    except BaseException:
        os.close(descriptor)
        raise


@contextmanager
def pin_inputs(inputs):
    with ExitStack() as handles:
        if os.name == "nt":
            for path, identity in inputs.items():
                handle = handles.enter_context(open_pinned_input(path))
                if not os.path.samestat(os.fstat(handle.fileno()), identity):
                    raise ValueError(f"input file changed before publication: {path}")
        yield


def collect(probe, a, b, controls, count, calibrate=calibration_ms):
    probe, a, b = (path.resolve() for path in (probe, a, b))
    controls = {name: path.resolve() for name, path in controls.items()}
    files = sorted({probe, a, b, *controls.values()}, key=str)
    inputs = {path: path.stat() for path in files}
    with pin_inputs(inputs):
        return collect_pinned(probe, a, b, controls, count, calibrate, files)


def collect_pinned(probe, a, b, controls, count, calibrate, files):
    def digest(path):
        hasher = hashlib.sha256()
        with path.open("rb") as handle:
            for chunk in iter(lambda: handle.read(1024 * 1024), b""):
                hasher.update(chunk)
        return hasher.hexdigest()

    pinned = {path: digest(path) for path in files}
    blocks = []
    orders = (("a", "b", "aa"), ("aa", "a", "b"), ("b", "aa", "a"))
    plugins = {"a": a, "aa": a, "b": b}
    with tempfile.TemporaryDirectory(prefix="pulp-editor-ab-win-") as directory:
        out = Path(directory) / "probe.json"

        def run(plugin):
            out.unlink(missing_ok=True)
            result = subprocess.run(
                [str(probe), "--format", "clap", "--plugin", str(plugin),
                 "--out", str(out)],
                capture_output=True, timeout=30, check=False,
            )
            if result.returncode != 0:
                reason = result.stderr.decode(errors="replace").strip()
                raise ValueError(f"probe exited {result.returncode}: {reason}")
            return json.loads(out.read_text(encoding="utf-8"), parse_float=Decimal)

        for index in range(count):
            before = calibrate()
            order = orders[index % len(orders)]
            block = {arm: run(plugins[arm]) for arm in order}
            # Calibrate around the A/A/B samples. Control cost is intentionally
            # higher and runs outside that bracket.
            block.update(calibration_before_ms=before, calibration_after_ms=calibrate())
            ordered_controls = list(controls.items())
            if index % 2:
                ordered_controls.reverse()
            block["controls"] = {name: run(plugin) for name, plugin in ordered_controls}
            blocks.append(block)
    if any(digest(path) != expected for path, expected in pinned.items()):
        raise ValueError("probe or plug-in file changed during collection")
    return {
        "blocks": blocks,
        "host": {"system": platform.system(), "version": platform.version(),
                 "machine": platform.machine()},
        "sha256": {str(path): value for path, value in pinned.items()},
    }


def check_output(output, inputs):
    try:
        destination = output.stat()
    except FileNotFoundError:
        destination = None
    for path, identity in inputs.items():
        if output == path or (destination is not None and os.path.samestat(destination, identity)):
            raise ValueError(f"output aliases an input: {path}")
        live = path.stat()
        if destination is not None and os.path.samestat(destination, live):
            raise ValueError(f"output aliases an input: {path}")
        if not os.path.samestat(live, identity):
            raise ValueError(f"input file changed before publication: {path}")


def saved_json(value, depth=0):
    """Encode observations without rounding Decimal values to binary floats."""
    if isinstance(value, Decimal):
        if not value.is_finite():
            raise ValueError("non-finite observation")
        return str(value)
    indent = "  " * depth
    if isinstance(value, dict) and value:
        entries = (f"{json.dumps(key)}: {saved_json(item, depth + 1)}"
                   for key, item in value.items())
        opening, closing = "{", "}"
    elif isinstance(value, list) and value:
        entries = (saved_json(item, depth + 1) for item in value)
        opening, closing = "[", "]"
    else:
        return json.dumps(value, allow_nan=False)
    child_indent = indent + "  "
    return opening + "\n" + child_indent + (",\n" + child_indent).join(entries) + "\n" + indent + closing


def publish(output, saved, inputs):
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(
            mode="w", encoding="utf-8", dir=output.parent, prefix=".editor-ab-", delete=False
        ) as handle:
            temporary = Path(handle.name)
            handle.write(saved_json(saved) + "\n")
        with pin_inputs(inputs):
            check_output(output, inputs)
            temporary.replace(output)
        temporary = None
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--probe", type=Path)
    ap.add_argument("--a", type=Path)
    ap.add_argument("--b", type=Path)
    ap.add_argument("--runs", type=int, default=10)
    ap.add_argument("--control", action="append", default=[], metavar="METRIC=CLAP")
    ap.add_argument("--out", type=Path, default=Path("editor-ab-win-runs.json"))
    ap.add_argument("--evaluate", type=Path)
    args = ap.parse_args(argv)
    try:
        if args.evaluate:
            saved = json.loads(args.evaluate.read_text(encoding="utf-8"), parse_float=Decimal)
        else:
            if not (args.probe and args.a and args.b) or args.runs < 5:
                ap.error("collection requires --probe, --a, --b and at least five runs")
            controls = {}
            for spec in args.control:
                name, sep, file = spec.partition("=")
                if not sep or not file or name not in THRESHOLDS or name in controls:
                    ap.error(f"invalid or duplicate control: {spec}")
                controls[name] = Path(file).resolve(strict=True)
            probe, a, b = (path.resolve(strict=True) for path in (args.probe, args.a, args.b))
            output = args.out.resolve()
            inputs = {path: path.stat() for path in (probe, a, b, *controls.values())}
            check_output(output, inputs)
            with pin_inputs(inputs):
                saved = collect(probe, a, b, controls, args.runs)
                check_output(output, inputs)
                publish(output, saved, inputs)
        report, code = evaluate(saved)
    except (ValueError, KeyError, TypeError, AttributeError, OverflowError, OSError, subprocess.TimeoutExpired) as exc:
        print(json.dumps({"verdict": "REFUSED", "reason": str(exc)}))
        return 2
    print(json.dumps(report, indent=2, allow_nan=False))
    return code
