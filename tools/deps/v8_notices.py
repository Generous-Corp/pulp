#!/usr/bin/env python3
"""List the third-party code inside the pinned V8 library in NOTICE.md.

    v8_notices.py --write    download the release's legal manifests, rewrite the list
    v8_notices.py --check    download them and fail if the list differs
    v8_notices.py            offline: fail if the list is for another V8 or was edited

The strict dependency audit runs the offline check, so a V8 pin move fails until
the list is written again. The manifests record the licenses found beside every
linked object. They give prebuilt compiler runtimes V8's own license, so those
are listed here from the manifests' toolchain inputs instead.
"""
from __future__ import annotations

import argparse
import hashlib
import html
import json
import re
import sys
import unicodedata
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BEGIN = re.compile(r"<!-- v8-components (\S+) metadata=([0-9a-f]{64}) list=([0-9a-f]{64}) -->\n")
END = "<!-- /v8-components -->\n"
REGENERATE = "run python3 tools/deps/v8_notices.py --write"
# License terms by a phrase every copy of the text has.
TERMS = (
    ("Apache-2.0 WITH LLVM-exception", r"LLVM Exceptions to the Apache"),
    ("Apache-2.0", r"Apache License,? Version 2\.0"),
    ("BSL-1.0", r"Boost Software License"),
    ("MIT", r"Permission is hereby granted, free of charge, to any person obtaining a copy of this software"),
    ("Unicode-3.0", r"UNICODE LICENSE V3"),
    ("BSD", r"Redistributions of source code must retain"),
    ("PSF-2.0", r"PYTHON SOFTWARE FOUNDATION LICENSE VERSION 2"),
    ("CC0-1.0", r"CC0 1\.0 Universal"),
    ("SunPro", r"Permission to use, copy, modify, and distribute this software is freely granted"),
    ("Zlib", r"must not be misrepresented; you must not claim that you wrote"),
)
# Crates vendored inside the Rust standard library; a new one needs its terms read.
# compiler_builtins is a package of the library itself, and its math part is MIT;
# its terms are its Cargo.toml's at V8's Rust revision, b8794ab3b96c.
COMPILER_BUILTINS = "MIT AND Apache-2.0 WITH LLVM-exception AND (MIT OR Apache-2.0)"
RUST_VENDORED = {"cfg-if": "MIT OR Apache-2.0", "hashbrown": "MIT OR Apache-2.0", "libc": "MIT OR Apache-2.0",
                 "memchr": "Unlicense OR MIT", "object": "MIT OR Apache-2.0", "rustc-demangle": "MIT OR Apache-2.0"}


# V8's own files that hold license text. The second pair says only that V8's LICENSE applies.
V8_OWN = {"LICENSE", "LICENSE.v8", "src/compiler/turboshaft/copying-phase.cc",
          "src/compiler/turboshaft/copying-phase.h"}


def printable(text: str) -> str:
    """Third-party text as one literal Markdown line; it must not format, link or hide anything."""
    if any(unicodedata.category(char) in ("Cc", "Cf", "Zl", "Zp") for char in text):
        raise ValueError(f"control character in {text!r}")
    text = re.sub(r"([\\`*_\[\]~|])", r"\\\1", html.escape(text, quote=False))
    return text.replace("://", ":\\//").replace("www.", "www\\.")  # no automatic links


def safe(value: str, pattern: str = r"[\w.+/-]+") -> str:
    """A path, revision or URL that needs no escaping."""
    if not re.fullmatch(pattern, value, re.ASCII) or ".." in value:
        raise ValueError(f"unexpected characters in {value!r}")
    return value


def fetch(url: str, sha256: str) -> dict:
    with urllib.request.urlopen(url, timeout=120) as response:
        data = response.read()
    if hashlib.sha256(data).hexdigest() != sha256:
        raise ValueError(f"{url} does not have SHA-256 {sha256}")
    return json.loads(data)


def legal_manifests(v8: dict) -> list[dict]:
    """Every platform's legal manifest, named and hashed by the pinned release metadata."""
    pin = v8["determinism"]
    url = pin["release_metadata_url"]
    metadata = fetch(url, pin["release_metadata_sha256"])
    if set(metadata["provenance"]) != set(metadata["assets"]):
        raise ValueError("the V8 release does not have a legal manifest for every archive")
    manifests = []
    for archive, record in sorted(metadata["provenance"].items()):
        name = record["legal_manifest"]
        manifest = fetch(url.rsplit("/", 1)[0] + "/" + name, re.search(r"\.sha256-([0-9a-f]{64})\.json$", name)[1])
        if manifest["archive"]["name"] != archive or manifest["gaps"] or not manifest["exhaustive"]:
            raise ValueError(f"{name} is not a complete manifest for {archive}")
        manifests.append(manifest)
    return manifests


def terms(text: str) -> list[str]:
    flat = re.sub(r"[\s*/#]+", " ", text)
    found = [name for name, phrase in TERMS if re.search(phrase, flat, re.I)]
    return [name for name in found if name != "Apache-2.0" or "Apache-2.0 WITH LLVM-exception" not in found]


def copyrights(text: str) -> list[str]:
    lines = (re.sub(r"[ \t]+", " ", line).strip(" */#") for line in re.split(r"\r?\n", text))
    return list(dict.fromkeys(
        line for line in lines if re.match(r"(?i)copyright\b.*(\d{4}|authors)", line) and "[yyyy]" not in line))


def component(key: str) -> str | None:
    """The bundled project a license file belongs to; None for V8's own files."""
    kind, _, path = key.partition(":")
    if kind != "source":
        raise ValueError(f"{key} is not a source file")
    if path in V8_OWN:
        return None
    safe(path)
    crate = re.match(r"third_party/rust/chromium_crates_io/vendor/([^/]+)-v([\d_]+)/", path)
    if crate:
        return f"{crate[1]} {crate[2].replace('_', '.')} (Rust)"
    borrowed = re.fullmatch(r"LICENSE\.(\w+)", path)
    if borrowed:
        return borrowed[1]
    directory = path.rpartition("/")[0]
    if not directory or directory.startswith("src/"):
        raise ValueError(f"{key} is neither a known V8 file nor in a bundled project")
    return directory.replace("third_party/", "").removesuffix("/src")


def platform_name(manifest: dict) -> str:
    """The archive's own platform, which tells the iOS simulator from a device."""
    name = re.match(r"v8-([\w-]+?)-m\d+-", manifest["archive"]["name"])
    if not name or not name[1].endswith("-" + manifest["target"]["arch"]):
        raise ValueError(f"no platform in {manifest['archive']['name']}")
    return name[1]


def components(manifests: list[dict]) -> list[str]:
    found: dict[str, dict] = {}
    every = {platform_name(manifest) for manifest in manifests}
    for manifest in manifests:
        platform = platform_name(manifest)
        repositories = manifest["repositories"]
        for key in sorted({key for keys in manifest["linked_objects"].values() for key in keys}):
            name = component(key)
            if name is None:
                continue
            path = key.partition(":")[2]
            repository = max((r for r in repositories if r == "." or path.startswith(r + "/")), key=lambda r: (r != ".", len(r)))
            pin = repositories[repository]
            relative = path if repository == "." else path[len(repository) + 1:]
            row = found.setdefault(name, {"platforms": set(), "files": {}})
            row["platforms"].add(platform)
            row["files"][path] = (safe(pin["remote"].removesuffix(".git"), r"https://[\w./-]+") + "/+/"
                                  + safe(pin["commit"], r"[0-9a-f]{40}") + "/" + relative,
                                  manifest["licenses"][key]["text"])
        inputs = "\n".join(manifest["toolchain_inputs"])
        toolchain = {}
        if any("rustlib/" in name for name in manifest["linked_objects"]):
            toolchain["Rust standard library"] = "MIT OR Apache-2.0"
            if "/library/compiler-builtins/" in inputs:
                toolchain["compiler_builtins (in the Rust standard library)"] = COMPILER_BUILTINS
            for crate, version in set(re.findall(r"/library/vendor/(.+?)-(\d[^/]*)/", inputs)):
                if crate not in RUST_VENDORED:
                    raise ValueError(f"Rust's standard library vendors {crate}, which has no recorded license")
                toolchain[f"{crate} {safe(version)} (in the Rust standard library)"] = RUST_VENDORED[crate]
        if "clang_rt." in inputs:
            toolchain["LLVM compiler-rt"] = "Apache-2.0 WITH LLVM-exception"
        for name, license_id in toolchain.items():
            found.setdefault(name, {"platforms": set(), "files": {}, "terms": license_id})["platforms"].add(platform)
    lines = []
    for name, row in sorted(found.items(), key=lambda item: item[0].lower()):
        texts = [text for _, (_, text) in sorted(row["files"].items())]
        for path, (_, text) in sorted(row["files"].items()):
            if not terms(text):
                print(f"v8-notices: warning: {name}: no known license terms in {path}", file=sys.stderr)
        license_id = row.get("terms") or ", ".join(dict.fromkeys(t for text in texts for t in terms(text)))
        if not license_id:
            raise ValueError(f"{name}: no known license terms in {', '.join(row['files'])}")
        owners = list(dict.fromkeys(line for text in texts for line in copyrights(text)))
        line = f"- **{name}**: {license_id}."
        if owners:
            line += " " + "; ".join(printable(owner) for owner in owners[:3]).rstrip(".,") + ("; and others." if len(owners) > 3 else ".")
        line += "".join(f" [{path.rpartition('/')[2]}]({url})" for path, (url, _) in sorted(row["files"].items()))
        if row["platforms"] != every:
            line += f" ({', '.join(sorted(row['platforms']))} only)"
        lines.append(line)
    return lines


def render(v8: dict, lines: list[str]) -> str:
    body = "\n".join(lines) + "\n"
    return (f"<!-- v8-components {v8['version']} metadata={v8['determinism']['release_metadata_sha256']} "
            f"list={hashlib.sha256(body.encode()).hexdigest()} -->\n{body}{END}")


def block(notice: str) -> tuple[re.Match, int]:
    begins = list(BEGIN.finditer(notice))
    if len(begins) != 1 or notice.count(END) != 1 or notice.index(END) < begins[0].end():
        raise ValueError("NOTICE.md needs exactly one v8-components list")
    return begins[0], notice.index(END)


def problems(v8: dict, notice: str) -> list[str]:
    """What is wrong with the checked-in list, without the network."""
    try:
        begin, end = block(notice)
    except ValueError as error:
        return [f"{error}; {REGENERATE}"]
    found = []
    if begin.group(1, 2) != (v8["version"], v8["determinism"]["release_metadata_sha256"]):
        found.append(f"NOTICE.md lists the components of {begin[1]}, but {v8['version']} is pinned; {REGENERATE}")
    if hashlib.sha256(notice[begin.end():end].encode()).hexdigest() != begin[3]:
        found.append(f"the V8 component list in NOTICE.md was edited by hand; {REGENERATE}")
    return found


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--write", action="store_true")
    mode.add_argument("--check", action="store_true")
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args(argv)
    path = args.root / "NOTICE.md"
    notice = path.read_text(encoding="utf-8")
    manifest = json.loads((args.root / "tools/deps/manifest.json").read_text(encoding="utf-8"))
    v8 = next(dep for dep in manifest["dependencies"] if dep["name"] == "V8")
    if args.write or args.check:
        begin, end = block(notice)
        lines = components(legal_manifests(v8))
        updated = notice[:begin.start()] + render(v8, lines) + notice[end + len(END):]
        if args.write:
            path.write_text(updated, encoding="utf-8")
            print(f"NOTICE.md lists {len(lines)} components of {v8['version']}")
            return 0
        found = [] if updated == notice else [f"NOTICE.md differs from the release's legal manifests; {REGENERATE}"]
    else:
        found = problems(v8, notice)
    for problem in found:
        print(f"v8-notices: {problem}", file=sys.stderr)
    if not found:
        print(f"v8-notices: OK, the list is for {v8['version']}")
    return 1 if found else 0


if __name__ == "__main__":
    raise SystemExit(main())
