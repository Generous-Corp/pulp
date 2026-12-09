"""Exercise each Windows probe measurement against a real CLAP HWND."""
import argparse
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import editor_ab_win as win


def require(condition, detail):
    if not condition:
        raise AssertionError(detail)


def check_planted_backend(base, planted):
    base_path, _ = win.read_run(base)
    planted_path, _ = win.read_run(planted)
    require(planted_path == ("fixture-other-gdi", *base_path[1:]), (base_path, planted_path))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--probe", required=True, type=Path)
    ap.add_argument("--fixture", required=True, type=Path)
    args = ap.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        out = Path(directory) / "probe.json"

        def invoke(plugin, mode="", code=0, lifecycle=(), reason=None):
            out.unlink(missing_ok=True)
            result = subprocess.run(
                [str(args.probe), "--format", "clap", "--plugin", str(plugin), "--out", str(out)],
                env=os.environ | {"EDITOR_AB_FIXTURE_MODE": mode}, timeout=20, check=False,
                stderr=subprocess.PIPE,
            )
            require(result.returncode == code, (mode, code, result.returncode, result.stderr))
            if reason is not None:
                require(reason in result.stderr.splitlines(), (mode, result.stderr))
            fixture_messages = tuple(
                line for line in result.stderr.splitlines() if line.startswith(b"fixture: ")
            )
            require(fixture_messages == lifecycle, (mode, fixture_messages, lifecycle))
            require(out.is_file() == (code == 0), (mode, code, out.exists()))
            return json.loads(out.read_text(encoding="utf-8")) if code == 0 else None

        bare = subprocess.run([str(args.probe)], timeout=20, check=False)
        require(bare.returncode == 2, bare.returncode)
        invoke(Path(directory) / "missing.clap", code=3)

        base_run = invoke(args.fixture)
        require(base_run.get("clap_id") == "org.pulp.editor-ab-fixture-win", base_run)
        base_path, base = win.read_run(base_run)
        require(base_path[:4] == ("gdi", "cpu-raster", "none", "none"), base_path)
        invoke(args.fixture, "descriptor-mismatch", code=3, lifecycle=(
            b"fixture: plugin initialized",
            b"fixture: plugin destroyed",
            b"fixture: entry deinitialized",
        ))
        changed = invoke(args.fixture, "descriptor-change", lifecycle=(b"fixture: descriptor changed",))
        changed_path, _ = win.read_run(changed)
        require(changed_path == base_path, (changed_path, base_path))

        gui_destroyed = b"fixture: GUI destroyed before parent HWND"
        hide_failure = (
            b"fixture: hide failed",
            gui_destroyed,
            b"fixture: parent HWND destroyed before plug-in",
            b"fixture: plugin destroyed",
            b"fixture: entry deinitialized",
        )
        invoke(args.fixture, "initial-hide-fail", code=4, lifecycle=hide_failure,
               reason=b"editor-ab-probe: initial CLAP editor hide failed")
        invoke(args.fixture, "final-hide-fail", code=4, lifecycle=(gui_destroyed, *hide_failure),
               reason=b"editor-ab-probe: final CLAP editor hide failed")
        timer_path, _ = win.read_run(invoke(args.fixture, "timer"))
        require(timer_path == base_path, timer_path)
        invoke(args.fixture, "timer-init-fail", code=3, lifecycle=(
            b"fixture: init timer unregistered during destroy",
            b"fixture: entry deinitialized",
        ))

        for mode, metric in (
            ("open", "editor_open_to_content_ms"), ("reopen", "reopen_to_content_ms"),
            ("close", "close_ms"), ("event", "main_ms_per_event"), ("rss", "max_rss_mb"),
        ):
            path, values = win.read_run(invoke(args.fixture, mode))
            require(path == base_path, (mode, path, base_path))
            samples = win.CLOSE_STEPS if metric == "close_ms" else (metric,)
            for sample in samples:
                delta = values[sample] - base[sample]
                require(delta >= win.THRESHOLDS[metric], (mode, sample, delta, values, base))

        missing = invoke(args.fixture, "missing")
        require(missing["editor_first_content_ms"] < 0, missing)
        require(missing["reopens"][0]["first_content_ms"] < 0, missing)

        input_content = invoke(args.fixture, "input-content")
        require(input_content["editor_first_content_ms"] < 0, input_content)
        moves = next(step for step in input_content["steps"] if step["name"] == "mouse_move")
        require(moves["events"] == 0, moves)
        require(input_content["reopens"][0]["first_content_ms"] < 0, input_content)

        check_planted_backend(base_run, invoke(args.fixture, "different"))

        switched = invoke(args.fixture, "switch")
        require(switched["editor_first_content_ms"] >= 0, switched)
        require(switched["path_receipt"]["backend"] == "gdi", switched)
        require(switched["path_receipt"]["path_changed"] is True, switched)
        require(win.receipt(switched["reopens"][0]) == base_path[:-2], switched)
        try:
            win.read_run(switched)
        except ValueError as error:
            require("changed within an editor session" in str(error), error)
        else:
            raise AssertionError("judge accepted a renderer change within an editor session")


if __name__ == "__main__":
    main()
