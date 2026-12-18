#!/usr/bin/env python3
"""Keep coverage SDK fixtures explicit about their Debug provider."""

from pathlib import Path
import sys


def main() -> int:
    root = Path(__file__).resolve().parents[2]
    checks = {
        root / "test/cmake/test_graph_file_reload_sdk_consumer.cmake":
        "list(APPEND _configure_args -DPULP_ALLOW_DEBUG_SDK=ON)",
        root / "test/cmake/test_spectral_replay_consumer.cmake":
        "set(_debug_sdk_arg -DPULP_ALLOW_DEBUG_SDK=ON)",
    }
    for path, marker in checks.items():
        text = path.read_text(encoding="utf-8")
        if "STREQUAL \"debug\"" not in text or marker not in text:
            print(f"{path}: missing conditional Debug-SDK acknowledgement", file=sys.stderr)
            return 1

    guard = (root / "test/cmake/test_debug_sdk_guard.cmake").read_text(encoding="utf-8")
    if '"debug-no-override"' not in guard:
        print("guard regression test lost its Debug negative control", file=sys.stderr)
        return 1
    print("coverage SDK fixtures acknowledge Debug providers; guard negative control present")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
