#!/usr/bin/env python3
"""Write the license texts of the third-party code inside Skia, Dawn and SDL3.

    bundled_license_texts.py --write    download the texts, rewrite the files
    bundled_license_texts.py --check    download them and fail if a file differs
    bundled_license_texts.py            offline: fail if a file is for other pins or was edited

Each file goes into that dependency's entry of the SDK's notices manifest through
`notice_texts` in manifest.json. The strict dependency audit runs the offline check.

The Skia release records the license file found beside every compiled source, for each
platform. That misses a license file which only refers to another one, and a license that
stands in a source file, so FILES names those. Texts are copied as they are.
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import json
import re
import sys
import urllib.parse
import urllib.request
from pathlib import Path

import license_texts

ROOT = Path(__file__).resolve().parents[2]
PATHS = {"Skia": "tools/deps/NOTICE-Skia.txt", "Dawn": "tools/deps/NOTICE-Dawn.txt",
         "SDL3": "tools/deps/NOTICE-SDL3.txt"}
# The Skia builds that the SDK packages contain.
PLATFORMS = ("mac-universal", "linux-x64", "linux-arm64", "win-x64", "win-arm64")
EXTERNALS = "third_party/externals/"
# (library, repository directory in the Skia tree, the files to copy). They are copied when
# the release names a license of that directory. Of a source file only its license comments.
FILES = {
    "Skia": (
        ("Skia's SPIR-V headers", ".", ("src/sksl/GLSL.std.450.h",)),
        ("libjpeg-turbo", EXTERNALS + "libjpeg-turbo", ("README.ijg",)),
        ("FreeType", EXTERNALS + "freetype", (
            "docs/FTL.TXT", "include/freetype/internal/fthash.h", "src/autofit/ft-hb-ft.c",
            "src/autofit/hb-script-list.h", "src/gzip/zlib.h")),
    ),
    "Dawn": (("Dawn's WebGPU header", EXTERNALS + "dawn", ("generator/templates/BSD_LICENSE",)),
             ("libjpeg-turbo", EXTERNALS + "libjpeg-turbo", ("README.ijg",))),
    "SDL3": (
        ("SDL3", ".", ("LICENSE.txt",)),
        ("HIDAPI", ".", ("src/hidapi/LICENSE.txt", "src/hidapi/LICENSE-bsd.txt")),
        ("yuv2rgb", ".", ("src/video/yuv2rgb/LICENSE",)),
        ("other code in SDL3", ".", (
            "src/libm/s_cos.c", "src/stdlib/SDL_qsort.c", "src/events/imKStoUCS.c",
            "src/joystick/controller_type.c", "src/filesystem/unix/SDL_sysfilesystem.c",
            "src/video/SDL_rotate.c", "src/video/stb_image.h", "src/video/khronos/KHR/khrplatform.h",
            "src/video/x11/edid-parse.c", "src/video/x11/xsettings-client.c",
            "src/video/x11/SDL_x11opengl.c")),
    ),
}
# Texts that lack a phrase in the upstream file itself.
ABRIDGED_UPSTREAM = {("icu", "LICENSE"): 1}  # the MIT license of ICU4J's sorttable.js
LICENSE_COMMENT = re.compile(r"copyright", re.I)
LICENSE_TERMS = re.compile(r"permission|redistribut|permitted|as-is|freely", re.I)


def download(url: str) -> bytes:
    if not url.startswith("https://"):
        raise ValueError(f"{url} is not an https address")
    with urllib.request.urlopen(url, timeout=120) as response:
        return response.read()


def on_github(address: str) -> bool:
    return urllib.parse.urlsplit(address).hostname == "github.com"


def source_address(remote: str, commit: str, path: str) -> str:
    if not re.fullmatch(r"[0-9a-f]{40}", commit) or not re.fullmatch(r"[\w./-]+", path) or ".." in path:
        raise ValueError(f"unexpected pin or path: {commit} {path}")
    remote = remote.removesuffix(".git")
    return f"{remote}/blob/{commit}/{path}" if on_github(remote) else f"{remote}/+/{commit}/{path}"


def read_source(address: str) -> str:
    if on_github(address):
        parts = urllib.parse.urlsplit(address)
        match = re.fullmatch(r"/([^/]+/[^/]+)/blob/([^/]+/[^/].*)", parts.path)
        if match is None:
            raise ValueError("expected a GitHub blob path with an owner, repository, ref and file")
        repository, pinned_file = match.groups()
        raw_address = parts._replace(netloc="raw.githubusercontent.com",
                                     path=f"/{repository}/{pinned_file}").geturl()
        return download(raw_address).decode()
    return base64.b64decode(download(address + "?format=TEXT")).decode()


def license_part(path: str, text: str) -> str:
    """The license comments of a source file; any other file whole."""
    if not path.endswith((".c", ".h")):
        return text
    comments = [comment for comment in re.findall(r"/\*.*?\*/", text, re.S)
                if LICENSE_COMMENT.search(comment) and LICENSE_TERMS.search(comment)]
    if not comments:
        raise ValueError(f"no license comment in {path}")
    return "\n".join(dict.fromkeys(comments))


def fill_template(text: str, address: str) -> str:
    """The license Dawn's build writes into webgpu.h from its template."""
    values = json.loads(read_source(address.partition("/generator/")[0] + "/src/dawn/dawn.json"))["_metadata"]
    return re.sub(r"\{\{metadata\.(\w+)\}\}", lambda match: values[match[1]], text)


def dependency(manifest: dict, name: str) -> dict:
    return next(dep for dep in manifest["dependencies"] if dep["name"] == name)


def sources(manifest: dict, name: str) -> list[str]:
    """What the texts of `name` were written from, as manifest.json pins it now."""
    if name == "SDL3":
        return [f"{name} {dependency(manifest, name)['upstream']['commit']}"]
    pins = dependency(manifest, "Skia")["determinism"]
    return [f"{pins['release_assets'][platform]['url'].rpartition('/')[2]} sha256 "
            f"{pins['release_assets'][platform]['sha256']} legal-manifest {pins['legal_manifests'][platform]}"
            for platform in PLATFORMS]


def legal_manifests(manifest: dict) -> dict[str, dict]:
    pins = dependency(manifest, "Skia")["determinism"]
    found = {}
    for platform in PLATFORMS:
        asset, sha256 = pins["release_assets"][platform], pins["legal_manifests"][platform]
        data = download(asset["url"].removesuffix(".zip") + f".legal-manifest.sha256-{sha256}.json")
        legal = json.loads(data)
        if hashlib.sha256(data).hexdigest() != sha256 or legal["archive"]["sha256"] != asset["sha256"]:
            raise ValueError(f"the legal manifest for {platform} does not have the pinned digests")
        if legal["gaps"] or not legal["exhaustive"]:
            raise ValueError(f"the legal manifest for {platform} is not complete")
        found[platform] = legal
    return found


def linked_licenses(name: str, legal: dict) -> set[str]:
    return {key for path, archive in legal["static_archives"].items()
            if ("dawn" in path.rpartition("/")[2]) == (name == "Dawn") for key in archive["licenses"]}


def repository_of(legal: dict, path: str) -> str:
    return max((r for r in legal["repositories"] if r == "." or path.startswith(r + "/")),
               key=lambda r: (r != ".", len(r)))


def collect(name: str, manifest: dict, legals: dict[str, dict]) -> str:
    # {text: [(library, address, platforms)]}
    texts: dict[str, list[tuple[str, str, frozenset[str]]]] = {}

    def add(library: str, address: str, text: str, platforms: set[str]) -> None:
        text = "\n".join(line.rstrip() for line in re.split(r"\r?\n", text)).strip("\n") + "\n"
        problems = license_texts.truncations(text)
        if len(problems) != ABRIDGED_UPSTREAM.get((library, address.rpartition("/")[2]), 0) or "{{" in text or re.search(r"[\x00-\x08\x0b\x0e-\x1f\x7f-\x9f]", text):
            raise ValueError(f"{address}: {problems or 'unexpected characters'}")
        texts.setdefault(text, []).append((library, address, frozenset(platforms)))

    if name == "SDL3":
        dep = dependency(manifest, name)
        for library, _, paths in FILES[name]:
            for path in paths:
                address = source_address(dep["repository"], dep["upstream"]["commit"], path)
                add(library, address, license_part(path, read_source(address)), set(PLATFORMS))
    else:
        found: dict[tuple[str, str], set[str]] = {}
        repositories: dict[str, set[str]] = {}
        pins, contents = {}, {}
        for platform, legal in legals.items():
            for key in linked_licenses(name, legal):
                kind, _, path = key.partition(":")
                if kind != "source":
                    raise ValueError(f"{key} is not a source file")
                repository = repository_of(legal, path)
                pin = legal["repositories"][repository]
                if pins.setdefault(repository, pin) != pin:
                    raise ValueError(f"the platforms pin different revisions of {repository}")
                text = legal["licenses"][key]["text"].replace("\r\n", "\n")
                if contents.setdefault(path, text) != text:
                    raise ValueError(f"the platforms have different texts of {path}")
                found.setdefault((repository, path), set()).add(platform)
                repositories.setdefault(repository, set()).add(platform)
        for (repository, path), platforms in sorted(found.items()):
            relative = path if repository == "." else path[len(repository) + 1:]
            parent = path.rpartition("/")[0].removeprefix(EXTERNALS).removeprefix("third_party/")
            library = re.sub(r"^(?:modules|include/third_party)/|/third_party(?=/)", "", parent) or "Skia"
            add(library, source_address(pins[repository]["remote"], pins[repository]["commit"], relative),
                contents[path], platforms)
        for library, repository, paths in FILES[name]:
            for path in paths:
                address = source_address(pins[repository]["remote"], pins[repository]["commit"], path)
                text = license_part(path, read_source(address))
                add(library, address, fill_template(text, address) if "{{" in text else text, repositories[repository])
    rule = "=" * 72 + "\n"
    body = ""
    for text, uses in sorted(texts.items(), key=lambda item: item[1][0][0].lower()):
        body += f"\n{rule}"
        for library, address, platforms in uses:
            only = "" if platforms == set(PLATFORMS) else f" ({', '.join(sorted(platforms))} only)"
            body += f"{library}: {address}{only}\n"
        body += f"{rule}\n{text}"
    return ("# @generated by tools/deps/bundled_license_texts.py --write\n"
            + license_texts.render(name, sources(manifest, name), body + "\n"))


def problems(manifest: dict, root: Path = ROOT) -> list[str]:
    """What is wrong with the checked-in files, without the network."""
    found = []
    for name in PATHS:
        path = root / PATHS[name]
        text = path.read_text(encoding="utf-8") if path.is_file() else ""
        found += license_texts.block_problems(name, text, sources(manifest, name))
        if dependency(manifest, name).get("notice_texts") != PATHS[name]:
            found.append(f"{name}: manifest.json needs \"notice_texts\": \"{PATHS[name]}\"")
    return found


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--write", action="store_true")
    mode.add_argument("--check", action="store_true")
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args(argv)
    manifest = json.loads((args.root / "tools/deps/manifest.json").read_text(encoding="utf-8"))
    found = []
    if args.write or args.check:
        legals = legal_manifests(manifest)
        for name in PATHS:
            path, text = args.root / PATHS[name], collect(name, manifest, legals)
            if args.write:
                path.write_text(text, encoding="utf-8")
            elif not path.is_file() or path.read_text(encoding="utf-8") != text:
                found.append(f"{PATHS[name]} differs from the pinned sources")
    found += problems(manifest, args.root)
    for problem in found:
        print(f"bundled-license-texts: {problem}", file=sys.stderr)
    if found:
        print("run python3 tools/deps/bundled_license_texts.py --write", file=sys.stderr)
    else:
        print("bundled-license-texts: OK, " + ", ".join(PATHS))
    return 1 if found else 0


if __name__ == "__main__":
    raise SystemExit(main())
