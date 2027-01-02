#!/usr/bin/env python3
"""Create deterministic WAV inputs for the shared audio facts/render gate tests."""

from __future__ import annotations

import math
import struct
from pathlib import Path


RATE = 48_000
FRAMES = RATE
ROOT = Path(__file__).resolve().parent


def write_float_wav(path: Path, channels: list[list[float]]) -> None:
    assert channels and all(len(channel) == len(channels[0]) for channel in channels)
    frames = len(channels[0])
    payload = b"".join(
        struct.pack("<" + "f" * len(channels), *(channels[ch][i] for ch in range(len(channels))))
        for i in range(frames)
    )
    # Python's wave module writes PCM format 1 even when the payload contains
    # float bits. Emit the small canonical IEEE-float WAV header directly.
    channels_count = len(channels)
    block_align = channels_count * 4
    fmt = struct.pack("<HHIIHH", 3, channels_count, RATE, RATE * block_align,
                      block_align, 32)
    riff_size = 4 + 8 + len(fmt) + 8 + len(payload)
    path.write_bytes(b"RIFF" + struct.pack("<I", riff_size) + b"WAVE" +
                     b"fmt " + struct.pack("<I", len(fmt)) + fmt +
                     b"data" + struct.pack("<I", len(payload)) + payload)


def main() -> None:
    sine = [0.25 * math.sin(2.0 * math.pi * 440.0 * i / RATE) for i in range(FRAMES)]
    sine_right = [0.25 * math.cos(2.0 * math.pi * 440.0 * i / RATE) for i in range(FRAMES)]
    silence = [0.0] * FRAMES
    nan = sine.copy()
    nan[FRAMES // 2] = float("nan")
    # The analyzer compares the final two 100 ms windows. Keep the prior
    # window quiet and step exactly at the start of the final window.
    tail_window = RATE // 10
    rising_tail = [0.02] * (FRAMES - tail_window) + [0.25] * tail_window
    clicks = [0.0] * FRAMES
    for beat in range(4):
        clicks[beat * RATE // 4] = 0.9
    clicks[: RATE // 50] = [1.2] * (RATE // 50)

    write_float_wav(ROOT / "clean_sine.wav", [sine, sine_right])
    write_float_wav(ROOT / "silence.wav", [silence])
    write_float_wav(ROOT / "non_finite.wav", [nan])
    write_float_wav(ROOT / "rising_tail.wav", [rising_tail])
    write_float_wav(ROOT / "click_track.wav", [clicks, clicks])


if __name__ == "__main__":
    main()
