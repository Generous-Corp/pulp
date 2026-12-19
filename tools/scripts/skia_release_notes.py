#!/usr/bin/env python3
"""Print the Skia release notes between two pins."""

import argparse
import re
from pathlib import Path
from urllib.request import urlopen

NOTES_URL = "https://raw.githubusercontent.com/google/skia/chrome/m{}/RELEASE_NOTES.md"
MILESTONE = re.compile(r"^Milestone ([0-9]+)\n-{3,}$", re.MULTILINE)
SEPARATOR = "\n\n* * *\n\n"


def select_notes(notes, old, target):
    sections = {}
    parts = MILESTONE.split("\n".join(notes.splitlines()))
    for heading, body in zip(parts[1::2], parts[2::2]):
        milestone = int(heading)
        if not old < milestone <= target:
            continue
        if milestone in sections:
            raise ValueError(f"duplicate milestone {milestone}")
        entries = body.strip("\n").removesuffix("\n* * *").strip("\n")
        if entries == "* * *":
            entries = ""
        sections[milestone] = f"Milestone {milestone}\n-------------\n{entries}".rstrip()

    for milestone in range(old + 1, target + 1):
        if milestone not in sections:
            raise ValueError(f"missing milestone {milestone}")
    return SEPARATOR.join(sections.values())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--from", dest="old", type=int, required=True, help="current pin")
    parser.add_argument("--to", dest="target", type=int, required=True, help="target pin")
    parser.add_argument("--file", type=Path, help="local RELEASE_NOTES.md for offline use")
    args = parser.parse_args()
    if args.old < 1 or args.old >= args.target:
        parser.error("--from must be lower than --to and positive")

    try:
        if args.file is None:
            with urlopen(NOTES_URL.format(args.target), timeout=30) as response:
                notes = response.read().decode("utf-8")
        else:
            notes = args.file.read_text(encoding="utf-8")
        print(select_notes(notes, args.old, args.target))
    except (OSError, ValueError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")


if __name__ == "__main__":
    main()
