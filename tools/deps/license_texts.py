#!/usr/bin/env python3
"""Tell a whole license text from a truncated one, offline.

`truncations` checks each license in a text separately: a permission grant must be
followed by its conditions and disclaimer before the next grant starts, so a complete
license further down never hides a truncated one. `missing_licenses` finds a text that
is empty or cut before its grant ends. `block_problems` checks a file that
bundled_license_texts.py wrote, alone or inside a notices entry, against the digest
it carries. `sdk_problems` checks an SDK package.
"""
from __future__ import annotations

import hashlib
import json
import re
from collections.abc import Callable, Iterable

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
# (license, phrase that applies it, phrase that ends its full text, which NOTICE.md may hold)
REFERENCES = (
    ("Apache-2.0", "licensed under the apache license, version 2.0", "end of terms and conditions"),
    ("OFL-1.1", "see the inter entry above for the full license text", "other dealings in the font software"),
    ("LicenseRef-PublicDomain", "public domain", ""),
)
BLOCK = re.compile(r"^License texts: (?P<name>.+)\n(?P<sources>(?:source .+\n)+)"
                   r"texts sha256 (?P<digest>[0-9a-f]{64})\n(?P<body>.*?)^End of license texts: (?P=name)$",
                   re.M | re.S)


def flatten(text: str) -> str:
    text = re.sub(r"(?m)^[ \t]*(?:/?\*+/?|//+|#+)", " ", text)
    return re.sub(r"\s+", " ", text).replace("\u2018", "'").replace("\u2019", "'").lower()


def licenses(text: str) -> list[tuple[str, list[str]]]:
    """(license, missing phrases) for each license that opens in `text`."""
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
    """The licenses of the SPDX expression `declared` that `text` does not hold whole.

    One side of an OR is enough. A license without a rule here is never found.
    """
    flat, full = flatten(text), flatten(text + notice)
    whole = {family for family, missing in licenses(text) if not missing}
    whole |= {name for name, applies, end in REFERENCES if applies in flat and end in full}
    return [part for part in declared.split(" AND ") if not whole & set(part.strip("()").split(" OR "))]


def digest(body: str) -> str:
    return hashlib.sha256(body.encode()).hexdigest()


def render(name: str, sources: list[str], body: str) -> str:
    return (f"License texts: {name}\n" + "".join(f"source {source}\n" for source in sources)
            + f"texts sha256 {digest(body)}\n{body}End of license texts: {name}\n")


def without_whole_blocks(text: str) -> str:
    """`text` without its generated blocks that match their digest: those were checked when written."""
    return BLOCK.sub(lambda block: block[0] if digest(block["body"]) != block["digest"] else "", text)


def block_problems(name: str, text: str, sources: list[str]) -> list[str]:
    """What is wrong with the generated texts for `name` in `text`.

    Each of `sources` must start one of the block's source lines.
    """
    blocks = [match for match in BLOCK.finditer(text) if match["name"] == name]
    if len(blocks) != 1:
        return [f"{name}: {len(blocks)} complete blocks of license texts, not one"]
    block = blocks[0]
    problems = []
    if digest(block["body"]) != block["digest"]:
        problems.append(f"{name}: the license texts are truncated or were edited")
    found = [line.removeprefix("source ") for line in block["sources"].splitlines()]
    problems += [f"{name}: the license texts do not cover {source}" for source in sources
                 if not any(line.startswith(source) for line in found)]
    return problems


NOTICES = "pulp-sdk/share/pulp/notices/"
# A shipped library, the CMake target it is known under in the notices manifest where
# the two names differ.
TARGETS = {"SDL3": "SDL3-static", "wgpu_native": "webgpu"}
LIBRARY = re.compile(r"pulp-sdk/(lib|external/skia-build)/(?:.+/)?(?:lib)?([^/]+?)"
                     r"(?:\.(?:a|lib|dll|dylib|so))+(?:\.\d+)*$")
SKIA_BUILDS = {"darwin-arm64": "mac-universal", "darwin-x64": "mac-universal",
               "windows-x64": "win-x64", "windows-arm64": "win-arm64"}


def sdk_problems(members: Iterable[str], read: Callable[[str], bytes], platform: str) -> list[str]:
    """What is missing from the license texts of an SDK package.

    Every third-party library in the package needs an entry in the notices manifest, and
    every entry a whole text. Skia, Dawn and SDL3 contain further libraries, so theirs
    must include the generated texts, for this platform's Skia build.
    """
    try:
        entries = json.loads(read(NOTICES + "notices.json"))["entries"]
        texts = {entry["name"]: read(NOTICES + entry["license_text"]) for entry in entries}
        declared = {entry["name"]: entry["license"] for entry in entries}
        targets = {target: entry["name"] for entry in entries for target in entry["required_by"]}
        notice = read("pulp-sdk/NOTICE.md").decode()
        problems = [f"{entry['name']}: the license text does not have the recorded SHA-256" for entry in entries
                    if hashlib.sha256(texts[entry["name"]]).hexdigest() != entry["sha256"]]
        decoded = {name: text.decode() for name, text in texts.items()}
    except (KeyError, TypeError, ValueError) as error:
        return [f"the notices manifest or a text it names is missing or damaged: {error!r}"]
    for name, text in decoded.items():
        problems += [f"{name}: {problem}" for problem in truncations(without_whole_blocks(text))]
        problems += [f"{name}: no whole {license_id} text"
                     for license_id in missing_licenses(declared[name], text, notice)]
    needed = set()
    for member in members:
        library = LIBRARY.fullmatch(member)
        if not library or library[1] == "lib" and library[2].startswith("pulp-"):
            continue
        if library[1] != "lib":
            needed |= {"Skia", "Dawn"}
        else:
            name = targets.get(TARGETS.get(library[2], library[2]))
            if name is None:
                problems.append(f"{library[2]}: no entry in the notices manifest names this library")
            elif name == "SDL3":
                needed.add(name)
    build = SKIA_BUILDS.get(platform, platform)
    for name in sorted(needed):
        source = "SDL3 " if name == "SDL3" else f"skia-build-{build}-gpu-release.zip "
        problems += block_problems(name, decoded.get(name, ""), [source])
    return problems
