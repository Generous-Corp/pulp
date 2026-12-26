#!/usr/bin/env python3
"""Tell a whole license text from a truncated one, offline.

`truncations` checks each license in a text separately: a permission grant must be
followed by its conditions and disclaimer before the next grant starts, so a complete
license further down never hides a truncated one. `missing_licenses` finds a text that
is empty or cut before its grant ends. `block_problems` checks a file that
bundled_license_texts.py wrote, alone or inside a notices entry, against the digest
it carries. `uncovered_libraries` checks SDK library attribution.
"""
from __future__ import annotations

import hashlib
import json
import re
from collections.abc import Iterator
from pathlib import PurePosixPath

# (license, pattern that opens the grant, patterns that must follow it before the next
# license opens). They are compared without case, whitespace or comment marks.
FAMILIES = (
    ("BSD-3-Clause", "redistribution and use in source and binary forms",
     ("redistributions of source code must retain", "redistributions in binary form must reproduce",
      "this software is provided", "possibility of such damage")),
    ("Zlib", "this software is provided 'as-is', without any express or implied",
     ("must not claim that you wrote the original software",
      "must not be misrepresented as being the original software",
      "may not be removed or altered from any source")),
    ("MIT", "permission is hereby granted, free of charge, to any person obtaining a copy of this software",
     ("without restriction", r"permission notice (?:\(including the next paragraph\) )?shall be included in all copies"
      "|permission notice appear in all copies", "dealings in|use or performance of this software")),
    ("Unicode-3.0", "permission is hereby granted, free of charge, to any person obtaining a copy of data files",
     ("without restriction", "permission notice appear with all copies", "use or performance of the data files")),
    # 0BSD is ISC without its condition, so only its name tells it from a truncated ISC text.
    ("ISC", r"(?:0bsd license (?:https:\S+ )?)?permission to use, copy, modify, and/or distribute this software",
     ("permission notice appear in all copies|^0bsd", "use or performance of this software")),
    ("Unlicense", "this is free and unencumbered software released into the public domain",
     ("in perpetuity of all present and future rights", "dealings in the software")),
    ("OFL-1.1", "sil open font license version 1.1 - 26 february 2007",
     ("permission (?:&|and) conditions", "termination", "other dealings in the font software")),
)
SPDX_TOKEN = re.compile(r"[A-Za-z0-9][A-Za-z0-9.+:-]*|[()]")
BLOCK_START = "License texts: "
LIBRARY = re.compile(
    r"(?:\.(?:a|lib|dll|dylib|so|bundle|node|pyd|rlib))(?:\.\d+)*$",
    re.IGNORECASE,
)
MAX_NOTICE_BYTES = 4 * 1024 * 1024


def flatten(text: str) -> str:
    text = re.sub(r"(?m)^[ \t]*(?:/?\*+/?|//+|#+)", " ", text)
    return re.sub(r"\s+", " ", text).replace("\u2018", "'").replace("\u2019", "'").lower()


def licenses(text: str) -> list[tuple[str, list[str]]]:
    """(license, missing phrases) for each license that opens in `text`."""
    if len(text.encode("utf-8")) > MAX_NOTICE_BYTES:
        raise ValueError("license text exceeds the notice size limit")
    # The shared Apache appendix follows the primary notice in sections such as
    # Yoga. It is checked separately by ``missing_licenses`` and must not supply
    # the end of an earlier MIT notice.
    text = re.split(
        r"(?im)^# appendix: apache license 2\.0 \(full text\)\s*$", text, maxsplit=1
    )[0]
    flat = flatten(text)
    opened = sorted((match.start(), family, phrases) for family, opener, phrases in FAMILIES
                    for match in re.finditer(opener, flat))
    ends = [start for start, _, _ in opened[1:]] + [len(flat)]
    return [(family, [phrase for phrase in phrases if not re.search(phrase, flat[start:end])])
            for (start, family, phrases), end in zip(opened, ends)]


def truncations(text: str) -> list[str]:
    """One message for each license in `text` that stops before its end."""
    return [f"{family} text without {', '.join(map(repr, missing))}" for family, missing in licenses(text) if missing]


def missing_licenses(declared: str, text: str, notice: str) -> list[str]:
    """Return unsatisfied terms of an SPDX expression. Invalid syntax raises ValueError."""
    primary = without_whole_blocks(text)
    flat = flatten(primary)
    whole = {family for family, missing in licenses(primary) if not missing}
    if "BSD-3-Clause" in declared and "neither the name of" not in flat:
        whole.discard("BSD-3-Clause")
    if "MIT" in declared and "other dealings in the software." not in flat:
        whole.discard("MIT")
    _, apache, appendix = notice.partition("# Appendix: Apache License 2.0 (full text)\n")
    appendix_flat = flatten(appendix)
    if (
        apache
        and flat.count("apache license, version 2.0") >= 2
        and "licensed under the apache license, version 2.0" in flat
        and len(appendix_flat) >= 10_000
        and "end of terms and conditions" in appendix_flat
    ):
        whole.add("Apache-2.0")
    _, inter, sections = notice.partition("## Inter\n")
    if (inter and "see the inter entry above for the full license text" in flat
            and ("OFL-1.1", []) in licenses(sections.partition("\n## ")[0])):
        whole.add("OFL-1.1")
    if re.search(
        r"public domain \(the tweetnacl authors disclaim all copyright;",
        flat,
    ):
        whole.add("LicenseRef-PublicDomain")

    tokens = list(SPDX_TOKEN.finditer(declared))
    if (not tokens or len(tokens) > 128
            or SPDX_TOKEN.sub("", declared).strip()):
        raise ValueError(f"invalid SPDX expression: {declared!r}")
    position = 0

    def take() -> str:
        nonlocal position
        if position == len(tokens):
            raise ValueError(f"incomplete SPDX expression: {declared!r}")
        token = tokens[position][0]
        position += 1
        return token

    def atom() -> bool:
        token = take()
        if token == "(":
            result = expression("OR")
            if take() != ")":
                raise ValueError(f"unclosed SPDX group: {declared!r}")
            return result
        if token in {"AND", "OR", "WITH", ")"}:
            raise ValueError(f"unexpected SPDX token: {token}")
        if position < len(tokens) and tokens[position][0] == "WITH":
            take()
            exception = take()
            if exception in {"AND", "OR", "WITH", "(", ")"}:
                raise ValueError(f"invalid SPDX exception: {exception}")
            token += " WITH " + exception
        return token in whole

    def expression(operator: str) -> bool:
        term = atom if operator == "AND" else lambda: expression("AND")
        found = term()
        while position < len(tokens) and tokens[position][0] == operator:
            take()
            right = term()
            found = (found and right) if operator == "AND" else (found or right)
        return found

    found = expression("OR")
    if position != len(tokens):
        raise ValueError(f"unexpected SPDX token: {tokens[position][0]}")
    return [] if found else [declared]


def digest(body: str) -> str:
    return hashlib.sha256(body.encode()).hexdigest()


def render(name: str, sources: list[str], body: str) -> str:
    return (f"License texts: {name}\n" + "".join(f"source {source}\n" for source in sources)
            + f"texts sha256 {digest(body)}\n{body}End of license texts: {name}\n")


def blocks(text: str) -> Iterator[tuple[int, int, str, list[str], str, str]]:
    """Yield spans and fields of complete generated blocks."""
    start = offset = 0
    name = recorded = ""
    sources: list[str] = []
    body: list[str] = []
    for line in text.splitlines(keepends=True):
        value = line.removesuffix("\n")
        if value.startswith(BLOCK_START):
            start, name = offset, value.removeprefix(BLOCK_START)
            recorded, sources, body = "", [], []
        elif name and not recorded:
            if value.startswith("source ") and len(value) > len("source "):
                sources.append(value.removeprefix("source "))
            elif sources and re.fullmatch(r"texts sha256 [0-9a-f]{64}", value):
                recorded = value.removeprefix("texts sha256 ")
            else:
                name = ""
        elif name:
            if value == f"End of license texts: {name}":
                yield start, offset + len(value), name, sources, recorded, "".join(body)
                name = ""
            else:
                body.append(line)
        offset += len(line)


def without_whole_blocks(text: str) -> str:
    """Remove generated blocks whose bodies match their digest."""
    kept = []
    end = 0
    for start, stop, _, _, recorded, body in blocks(text):
        if digest(body) == recorded:
            kept.append(text[end:start])
            end = stop
    return "".join(kept) + text[end:]


def block_problems(name: str, text: str, sources: list[str]) -> list[str]:
    """What is wrong with the generated texts for `name` in `text`."""
    matching = [(found, recorded, body) for _, _, label, found, recorded, body in blocks(text)
                if label == name]
    if len(matching) != 1:
        return [f"{name}: {len(matching)} complete blocks of license texts, not one"]
    found, recorded, body = matching[0]
    problems = []
    if digest(body) != recorded:
        problems.append(f"{name}: the license texts are truncated or were edited")
    problems += [f"{name}: the license texts do not cover {source}" for source in sources
                 if not any(line.startswith(source) for line in found)]
    return problems


NOTICES = "pulp-sdk/share/pulp/notices/"
SKIA_BUILDS = {
    "darwin-arm64": "mac", "darwin-x64": "mac",
    "linux-arm64": "linux", "linux-x64": "linux",
    "windows-arm64": "win", "windows-x64": "win",
}
# The pinned desktop release assets have the same component names across slices.
SKIA_COMPONENTS = (
    "dawn_combined", "jsonreader", "skia", "skottie", "skparagraph", "skresources",
    "sksg", "skshaper", "skunicode_core", "skunicode_icu", "svg",
)
TARGETS = {"sdl3": "sdl3-static", "wgpu_native": "webgpu", "v8": "v8::v8"}


def skia_members(platform: str) -> set[str]:
    if platform not in SKIA_BUILDS:
        return set()
    layout = f"pulp-sdk/external/skia-build/build/{SKIA_BUILDS[platform]}-gpu/lib/release"
    if platform == "windows-arm64":
        layout += "/arm64"
    windows = platform.startswith("windows-")
    return {f"{layout}/{stem}.lib" if windows else f"{layout}/lib{stem}.a"
            for stem in SKIA_COMPONENTS}


def uncovered_libraries(members: set[str], first_party: set[str], platform: str,
                        entries: list[dict]) -> Iterator[str]:
    """Find libraries without attribution in the trusted SDK notice sources."""
    known_targets = {
        target.casefold() for entry in entries for target in entry["required_by"]
    }
    bundled = {name.casefold() for name in skia_members(platform)}
    first_party = {name.casefold() for name in first_party}
    for original in sorted(members):
        member = original.casefold()
        if member in first_party or member in bundled:
            continue
        leaf = PurePosixPath(member).name
        suffix = LIBRARY.search(leaf)
        if suffix is None:
            continue
        stem = leaf[:suffix.start()].removesuffix(".dll")
        targets = {TARGETS.get(name, name) for name in (stem, stem.removeprefix("lib"))}
        if (member.rpartition("/")[0] in {"pulp-sdk/lib", "pulp-sdk/bin"}
                and not known_targets.isdisjoint(targets)):
            continue
        yield original
