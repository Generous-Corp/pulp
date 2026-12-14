#!/usr/bin/env python3
"""Count the distinct colours in an 8-bit RGB or RGBA PNG.

    python3 -I png_colors.py <file.png> [--min-colors N] [--max-share F]

Prints "<distinct colours> <largest colour's share of the pixels>" and exits 0
when the image has at least N distinct colours (default 16) and no single
colour covers more than F of it (default 0.98), else 1. A blank or uniform
editor frame fails; a frame with any drawn control passes. Exit 2 when the
file is not a PNG this reads (8-bit, colour type 2 or 6, no interlace).
"""

from __future__ import annotations

import argparse
import struct
import sys
import zlib
from collections import Counter


def read_png(path: str) -> tuple[int, int, int, bytes]:
    data = open(path, "rb").read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG")
    pos, idat = 8, b""
    width = height = channels = 0
    while pos < len(data):
        (length,) = struct.unpack(">I", data[pos:pos + 4])
        kind = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if kind == b"IHDR":
            width, height, depth, colour, _, _, interlace = struct.unpack(">IIBBBBB", body)
            if depth != 8 or colour not in (2, 6) or interlace != 0:
                raise ValueError(f"unsupported PNG (depth {depth}, colour {colour}, interlace {interlace})")
            channels = 3 if colour == 2 else 4
        elif kind == b"IDAT":
            idat += body
        elif kind == b"IEND":
            break
    return width, height, channels, zlib.decompress(idat)


def unfilter(width: int, height: int, channels: int, raw: bytes) -> list[bytes]:
    stride = width * channels
    rows: list[bytes] = []
    previous = bytearray(stride)
    pos = 0
    for _ in range(height):
        kind = raw[pos]
        line = bytearray(raw[pos + 1:pos + 1 + stride])
        pos += 1 + stride
        for i in range(stride):
            left = line[i - channels] if i >= channels else 0
            up = previous[i]
            corner = previous[i - channels] if i >= channels else 0
            if kind == 1:
                line[i] = (line[i] + left) & 0xFF
            elif kind == 2:
                line[i] = (line[i] + up) & 0xFF
            elif kind == 3:
                line[i] = (line[i] + ((left + up) >> 1)) & 0xFF
            elif kind == 4:
                p = left + up - corner
                pa, pb, pc = abs(p - left), abs(p - up), abs(p - corner)
                predictor = left if pa <= pb and pa <= pc else (up if pb <= pc else corner)
                line[i] = (line[i] + predictor) & 0xFF
        rows.append(bytes(line))
        previous = line
    return rows


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("png")
    parser.add_argument("--min-colors", type=int, default=16)
    parser.add_argument("--max-share", type=float, default=0.98)
    args = parser.parse_args()
    try:
        width, height, channels, raw = read_png(args.png)
    except (OSError, ValueError, zlib.error, struct.error) as error:
        print(f"png_colors: {args.png}: {error}", file=sys.stderr)
        return 2
    counts: Counter[bytes] = Counter()
    for row in unfilter(width, height, channels, raw):
        for x in range(0, len(row), channels):
            counts[row[x:x + channels]] += 1
    total = width * height
    share = counts.most_common(1)[0][1] / total if total else 1.0
    print(f"{len(counts)} {share:.4f}")
    return 0 if len(counts) >= args.min_colors and share <= args.max_share else 1


if __name__ == "__main__":
    sys.exit(main())
