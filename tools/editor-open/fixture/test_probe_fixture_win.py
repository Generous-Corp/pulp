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


def check_planted_backend(base, planted):
    base_path, _ = win.read_run(base)
    planted_path, _ = win.read_run(planted)
    assert planted_path == ("fixture-other-gdi", *base_path[1:]), (base_path, planted_path)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--probe", required=True, type=Path)
    ap.add_argument("--fixture", required=True, type=Path)
    args = ap.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        out = Path(directory) / "probe.json"

        def invoke(plugin, mode="", code=0):
            out.unlink(missing_ok=True)
            result = subprocess.run(
                [str(args.probe), "--format", "clap", "--plugin", str(plugin), "--out", str(out)],
                env=os.environ | {"EDITOR_AB_FIXTURE_MODE": mode}, timeout=20, check=False,
            )
            assert result.returncode == code, (mode, code, result.returncode)
            assert out.is_file() == (code == 0), (mode, code, out.exists())
            return json.loads(out.read_text(encoding="utf-8")) if code == 0 else None

        bare = subprocess.run([str(args.probe)], timeout=20, check=False)
        assert bare.returncode == 2, bare.returncode
        invoke(Path(directory) / "missing.clap", code=3)

        base_run = invoke(args.fixture)
        base_path, base = win.read_run(base_run)
        assert base_path[:4] == ("gdi", "cpu-raster", "none", "none"), base_path
        timer_path, _ = win.read_run(invoke(args.fixture, "timer"))
        assert timer_path == base_path, timer_path

        for mode, metric in (
            ("open", "editor_open_to_content_ms"), ("reopen", "reopen_to_content_ms"),
            ("close", "close_ms"), ("event", "main_ms_per_event"), ("rss", "max_rss_mb"),
        ):
            path, values = win.read_run(invoke(args.fixture, mode))
            assert path == base_path, (mode, path, base_path)
            delta = values[metric] - base[metric]
            assert delta >= win.THRESHOLDS[metric], (mode, delta, values, base)

        missing = invoke(args.fixture, "missing")
        assert missing["editor_first_content_ms"] < 0, missing
        assert missing["reopens"][0]["first_content_ms"] < 0, missing

        input_content = invoke(args.fixture, "input-content")
        assert input_content["editor_first_content_ms"] < 0, input_content
        moves = next(step for step in input_content["steps"] if step["name"] == "mouse_move")
        assert moves["events"] == 0, moves
        assert input_content["reopens"][0]["first_content_ms"] < 0, input_content

        check_planted_backend(base_run, invoke(args.fixture, "different"))


if __name__ == "__main__":
    main()
