#!/usr/bin/env python3
"""Tell a whole license text from a truncated one, offline.

`truncations` compares recognized bodies with complete templates.
`missing_licenses` checks declared SPDX terms against the bodies in an SDK notice.
`block_problems` verifies generated notice blocks against their recorded digests.
`uncovered_libraries` checks SDK library attribution.
"""
from __future__ import annotations

import hashlib
import json
import re
from collections.abc import Iterator
from functools import lru_cache
from pathlib import Path, PurePosixPath

# Openers locate bodies in notices that also contain project descriptions or other licenses.
OPENERS = re.compile(
    r"\b(?:(?P<bsd>redistribution and use in source and binary forms)"
    r"|(?P<zlib>this software is provided 'as-is', without any express or implied)"
    r"|(?P<mit>permission is hereby granted, free of charge, to any person obtaining a copy of (?:this|the) software)"
    r"|(?P<unicode>permission is hereby granted, free of charge, to any person obtaining a copy of data files)"
    r"|(?P<zero>0bsd license (?:https:\S+ )?)?(?P<isc>permission to use, copy, modify, and/or distribute this software)"
    r"|(?P<unlicense>this is free and unencumbered software)"
    r"|(?P<ofl>sil open font license version 1\.1)"
    r"|(?P<public_domain>public domain \(the tweetnacl authors))"
)
TEMPLATE_NAMES = {
    "bsd": ("BSD-3-Clause", "BSD-2-Clause"),
    "zlib": ("Zlib",),
    "mit": ("MIT", "ICU"),
    "unicode": ("Unicode-3.0",),
    "isc": ("ISC",),
    "unlicense": ("Unlicense",),
    "ofl": ("OFL-1.1",),
    "public_domain": ("LicenseRef-PublicDomain",),
}
APACHE_APPENDIX = "# Appendix: Apache License 2.0 (full text)"
BSD_DISCLAIMER = {
    "warranty_holder": "the copyright holders and contributors",
    "warranty_comma": "",
    "liability_holder": "the copyright owner or contributors",
}
MIT_STANDARD = {
    "rights_proviso": "",
    "sublicense": "sublicense",
    "next_paragraph": "",
    "noninfringement": "noninfringement",
    "mit_liability_holder": "the authors or copyright holders",
}
KHRONOS_NOTE = (
    "modifications to this file may mean it no longer accurately reflects khronos standards. "
    "the unmodified, normative versions of khronos specifications and header information "
    "are located at https://www.khronos.org/registry/ "
)
# Each row is an observed wording. Holder slots take literal names, so a change to
# an adjacent condition cannot be swallowed by a wildcard.
VARIANTS = {
    "BSD-3-Clause": [
        {**BSD_DISCLAIMER, "endorsement_holder": "the name of " + name, "liability_holder": liability}
        for name, liability in (
            ("the copyright holder", "the copyright owner or contributors"),
            ("the copyright holder", "the copyright holder or contributors"),
            ("google inc.", "the copyright owner or contributors"),
            ("google", "the copyright holder or contributors"),
            ("google llc", "the copyright owner or contributors"),
            ("the tabe project", "the regents or contributors"),
            ("the computer systems and communication lab", "the regents or contributors"),
            ("signal 11 software", "the copyright holder or contributors"),
            ("yuv2rgb", "the copyright holder or contributors"),
        )
    ] + [
        {**BSD_DISCLAIMER, "endorsement_holder": "the name of the libjpeg-turbo project",
         "warranty_comma": ",", "liability_holder": "the copyright holders or contributors"},
        {**BSD_DISCLAIMER, "endorsement_holder": "the name myanmar karen word lists,",
         "liability_holder": "the copyright holder or contributors"},
    ],
    "BSD-2-Clause": [
        {**BSD_DISCLAIMER, "bsd2_proviso": "provided"},
        {**BSD_DISCLAIMER, "bsd2_proviso": "provided",
         "liability_holder": "the copyright holder or contributors"},
        {**BSD_DISCLAIMER, "bsd2_proviso": "providing",
         "warranty_holder": "the author", "liability_holder": "the author"},
    ],
    "MIT": [
        MIT_STANDARD,
        {**MIT_STANDARD, "noninfringement": "non-infringement"},
        {**MIT_STANDARD, "mit_liability_holder": "the computing research lab or new mexico state university"},
        {**MIT_STANDARD, "next_paragraph": " (including the next paragraph)"},
        {**MIT_STANDARD, "rights_proviso": " on", "sublicense": "sub license",
         "next_paragraph": " (including the next paragraph)", "noninfringement": "non-infringement",
         "mit_liability_holder": "the authors"},
    ],
    "MIT (Khronos)": [
        {"khronos_note": "", "khronos_comma_space": " "},
        {"khronos_note": KHRONOS_NOTE, "khronos_comma_space": ""},
        {"khronos_note": KHRONOS_NOTE, "khronos_comma_space": " "},
    ],
}
SPDX_TOKEN = re.compile(r"[A-Za-z0-9][A-Za-z0-9.+:-]*|[()]")
BLOCK_START = "License texts: "
LIBRARY = re.compile(
    r"(?:\.(?:a|lib|dll|dylib|so|bundle|node|pyd|rlib))(?:\.\d+)*$",
    re.IGNORECASE,
)
MAX_NOTICE_BYTES = 4 * 1024 * 1024


def strip_layout(text: str) -> str:
    text = re.sub(r"(?m)^[ \t]*(?:(?:/?\*+/?|//+|#+)[ \t]*)+", "", text)
    return re.sub(r"(?im)^[ \t]*(?:[-*.]|[1-3]\.)[ \t]+(?=(?:Redistributions|Neither)\b)", "", text)


def flatten(text: str) -> str:
    return " ".join(text.lower().translate(str.maketrans("‘’", "''"))
                    .replace("``as is''", '"as is"').split())


@lru_cache(maxsize=1)
def templates() -> dict[str, list[str]]:
    path = Path(__file__).resolve().parents[2] / "tools/deps/license_templates.txt"
    source = path.read_text(encoding="utf-8")
    pairs = re.split(r"(?m)^\[([^\]\n]+)\]$", source)[1:]
    forms = {name: [flatten(body.format(**row)) for row in VARIANTS.get(name, [{}])]
             for name, body in zip(pairs[::2], pairs[1::2])}
    forms["MIT"].extend(forms.pop("MIT (Khronos)"))
    return forms


def first_difference(text: str, expected: list[str], *,
                     lengths: set[int] | None = None) -> str | None:
    """Report the first differing words from the closest complete template."""
    actual = text.split()
    best = -1
    message = ""
    for body in expected:
        words = body.split()
        index = 0
        for found, wanted in zip(actual, words):
            if found != wanted:
                break
            index += 1
        at_end = index == len(actual) if lengths is None else len(body) in lengths
        if index == len(words) and at_end:
            return None
        if index > best:
            best = index
            wanted = " ".join(words[index:index + 5]) or "<end of license>"
            found = " ".join(actual[index:index + 5])[:80] or "<end of text>"
            message = f"expected {wanted!r}, found {found!r}"
    return message


def license_matches(text: str) -> Iterator[dict[str, str | None]]:
    if len(text.encode("utf-8")) > MAX_NOTICE_BYTES:
        raise ValueError("license text exceeds the notice size limit")
    # The shared Apache appendix cannot supply terms for an earlier license.
    text = re.split(r"(?m)^" + re.escape(APACHE_APPENDIX) + r"\s*$", text, maxsplit=1)[0]
    # Compiled-in notices can end at a fence or a divider without a blank line.
    layout = strip_layout(text)
    layout = re.sub(r"(?m)^[ \t]*(-{3,}|={3,}|```(?:text)?)[ \t]*$", r"\n\1\n", layout)
    paragraphs = [part for paragraph in re.split(r"\n[ \t]*\n", layout) if (part := flatten(paragraph))]
    paragraph_ends = set()
    offset = 0
    for paragraph in paragraphs:
        offset += len(paragraph)
        paragraph_ends.add(offset)
        offset += 1
    flat = " ".join(paragraphs)
    openers = list(OPENERS.finditer(flat))
    ends = [match.start() for match in openers[1:]] + [len(flat)]
    for match, end in zip(openers, ends):
        names = ("0BSD",) if match["zero"] else TEMPLATE_NAMES[match.lastgroup]
        start = match.start("isc") if match["zero"] else match.start()
        body = flat[start:end]
        lengths = {len(variant) for name in names for variant in templates()[name]
                   if start + len(variant) in paragraph_ends}
        yield {name: first_difference(body, templates()[name], lengths=lengths) for name in names}


def truncations(text: str) -> list[str]:
    """One message per recognized body with no matching template."""
    return [f"{next(iter(matches))} text differs from its template ({next(iter(matches.values()))})"
            for matches in license_matches(text) if None not in matches.values()]


def missing_licenses(declared: str, text: str, notice: str) -> list[str]:
    """Return an unsatisfied SPDX expression and any template differences."""
    primary = without_whole_blocks(text)
    flat = flatten(strip_layout(primary))
    matches = list(license_matches(primary))
    whole = {family for choices in matches for family, error in choices.items() if error is None}
    # A malformed body of a declared family cannot borrow a complete copy later in the notice.
    whole.difference_update(family for choices in matches if None not in choices.values() for family in choices)
    _, apache, appendix = notice.partition(APACHE_APPENDIX + "\n")
    if (apache and flat.count("apache license, version 2.0") >= 2
            and "licensed under the apache license, version 2.0" in flat):
        fenced = re.search(r"(?ms)^```[ \t]*\n(.*?)^```[ \t]*$", appendix)
        body = flatten(fenced[1]) if fenced else ""
        error = first_difference(body, templates()["Apache-2.0"])
        if error is None:
            whole.add("Apache-2.0")
        else:
            matches.append({"Apache-2.0": error})
    _, inter, sections = notice.partition("## Inter\n")
    if (inter and "see the inter entry above for the full license text" in flat
            and any(choices.get("OFL-1.1", "") is None
                    for choices in license_matches(sections.partition("\n## ")[0]))):
        whole.add("OFL-1.1")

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
    if found:
        return []
    terms = {token[0] for token in tokens}
    differences = {}
    for choices in matches:
        for family, error in choices.items():
            if family in terms and family not in whole and error:
                differences.setdefault(family, error)
    return [declared, *(f"{family} {error}" for family, error in differences.items())]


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
