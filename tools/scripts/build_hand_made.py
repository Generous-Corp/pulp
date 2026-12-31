#!/usr/bin/env python3
"""Whether a build output folder holds a file that no build can make again.

A design document saved in an ignored `build-*` folder was deleted with its
worktree: git hides ignored files, and a folder's name, or even the
CMakeCache.txt beside the document, says nothing about the document.
clean_worktree_builds.sh asks here before it removes a build folder. The same
check is scripts/hand_made.py in TartCI; change both.

    build_hand_made.py FOLDER [CHECKOUT]    exit 0 none, 1 found (its path on
                                            stdout), 2 could not look

`found` returns the first such file, UNREADABLE when it could not look, or
None. The caller keeps the folder for anything but None.

A document (DOCUMENTS) counts as hand-made unless the build's own files name
its path (build.ninja, Makefile, install manifests), git tracks the same
content in the checkout around it, or, for the kinds a build writes too
(WRITTEN), a tracked build script there names the file or the build writes into
the same subfolder. So what the build wrote does not keep the folder. Folders
that only a tool writes (TOOL_DIRS, BUNDLES) are not entered. When git cannot
answer, the file counts as hand-made: keeping a folder is the safe mistake.
"""

from __future__ import annotations

import os
import pathlib
import re
import subprocess
import sys
import time
from typing import Callable

Runner = Callable[..., subprocess.CompletedProcess]

UNREADABLE = "a folder that could not be read"
#: What people and agents write or save: text, office files, drawings, patches,
#: archives, scripts and notebooks. Build text files are named by the build.
DOCUMENTS = frozenset("""
.md .markdown .mdx .rst .adoc .org .txt .rtf .tex .pdf .doc .docx .odt .pages .xls .xlsx .numbers
.ods .csv .tsv .ppt .pptx .key .odp .fig .sketch .svg .psd .ai .drawio .excalidraw .patch .diff
.bundle .zip .tgz .gz .7z .eml .ipynb .py .sh .rb .sql .sqlite .db .env .pem .p12
.html .htm .png .jpg .jpeg .gif .heic .webp .wav .aif .aiff .mp3 .flac .mid .mov .mp4
""".split())
#: Folders only CMake, a package manager, a plug-in framework or a test suite (test-tmp)
#: writes into, whatever holds them.
TOOL_DIRS = frozenset({"CMakeFiles", "_deps", ".cmake", "node_modules", "licenses",
                       "JuceLibraryCode", "__pycache__", "test-tmp"})
#: More of them, by the name of the output folder itself.
KIND_DIRS = {
    "target": frozenset({"debug", "release", "doc", "package"}),
    ".build": frozenset({"debug", "release", "checkouts", "repositories", "artifacts"}),
    "DerivedData": frozenset({"SourcePackages", "ModuleCache.noindex", "Index.noindex"}),
}
BUNDLES = (".app", ".appex", ".component", ".vst3", ".clap", ".framework", ".dSYM", ".xcresult",
           ".bundle", ".aaxplugin", ".lv2", ".dir", ".build")
#: Files in the folder itself in which the build names what it makes.
BUILD_LISTS = ("build.ninja", "Makefile", "install_manifest.txt", ".ninja_log")
#: CMake writes these itself and names them nowhere.
CMAKE_TEXT = re.compile(r"(CMakeCache|install_manifest[\w.-]*|TargetDirectories|CTestCostData|CTestCheckpoint)\.txt")
CONFIG = re.compile(r"(?<=.{8})[-_](?:Release|Debug|RelWithDebInfo|MinSizeRel)\.")
MAX_ENTRIES = 300_000
#: For one folder, the git questions included.
TIME_LIMIT_S = 120.0
WRITTEN = (".txt", ".tsv", ".csv", ".py", ".sh", ".js", ".svg", ".png", ".html", ".wav")
#: Tracked files that can write one of the WRITTEN kinds during a build.
SCRIPTS = ("CMakeLists.txt", "*/CMakeLists.txt", "*.cmake", "*.cmake.in", "*.py", "*.sh", "*.js",
           "*.mjs", "*.rs")


def _documents(folder: pathlib.Path, left: Callable[[], float]) -> list[str] | None:
    """Relative paths of the documents in `folder`, or None when not all could be read."""
    found: list[str] = []
    skip = TOOL_DIRS | KIND_DIRS.get(folder.name, frozenset())
    # Every folder in node_modules is a package.
    flat = folder.name == "node_modules"
    seen = 0
    stack = [(str(folder), "")]
    while stack:
        current, prefix = stack.pop()
        try:
            entries = list(os.scandir(current))
        except FileNotFoundError:
            if not prefix:
                return None
            continue
        except OSError:
            return None
        seen += len(entries)
        if seen > MAX_ENTRIES or left() <= 0:
            return None
        for entry in entries:
            try:
                is_dir = entry.is_dir(follow_symlinks=False)
            except OSError:
                return None
            if is_dir:
                if not flat and entry.name not in skip and not entry.name.endswith(BUNDLES):
                    stack.append((entry.path, f"{prefix}{entry.name}/"))
            elif not entry.is_symlink() and (
                    os.path.splitext(entry.name)[1].lower() in DOCUMENTS
                    or entry.name in DOCUMENTS) and not CMAKE_TEXT.fullmatch(entry.name):
                found.append(prefix + entry.name)
    return sorted(found)


def _named_by_build(folder: pathlib.Path, documents: list[str]) -> set[str]:
    """The documents whose path the build's own lists contain."""
    named: set[str] = set()
    for name in BUILD_LISTS:
        try:
            with (folder / name).open(encoding="utf-8", errors="replace") as handle:
                # Ninja and make escape a space in a path.
                body = handle.read().replace("$ ", " ").replace("\\ ", " ")
        except OSError:
            continue
        words = set(re.split(r"[\s|:]+", body))
        named.update(d for d in documents if d in words or str(folder / d) in words
                     or (" " in d and d in body))
        # A listing beside the build's own output in a subfolder is the build's too.
        folders = {os.path.dirname(word.removeprefix(f"{folder}/")) for word in words}
        named.update(d for d in documents if d.lower().endswith(WRITTEN)
                     and os.path.dirname(d) and os.path.dirname(d) in folders)
    return named


def _tracked(folder: pathlib.Path, documents: list[str], checkout: pathlib.Path | None,
             runner: Runner, left: Callable[[], float]) -> set[str]:
    """The documents git tracks with the same content, and those of the WRITTEN kinds a build script names."""
    if checkout is None or not documents:
        return set()

    def git(*args: str, stdin: str | None = None) -> str:
        proc = runner(["git", "--no-optional-locks", "-C", str(checkout), *args],
                      capture_output=True, text=True, encoding="utf-8", timeout=max(0.1, left()), check=False,
                      input=stdin)
        return proc.stdout if proc.returncode == 0 else ""

    paths = [d for d in documents if "\n" not in d]
    try:
        # A script writes "tests-$<CONFIG>.txt": look for the part before the configuration.
        texts = {d: CONFIG.split(os.path.basename(d))[0]
                 for d in paths if d.lower().endswith(WRITTEN)}
        patterns = [part for text in sorted(set(texts.values())) for part in ("-e", text)]
        scripts = set(git("grep", "-hoIF", *patterns, "--", *SCRIPTS).splitlines()) \
            if texts else set()
        blobs = {line.split()[1] for line in git("ls-files", "-s").splitlines() if line.split()[1:]}
        ids = git("hash-object", "--no-filters", "--stdin-paths",
                  stdin="".join(f"{folder / d}\n" for d in paths)).split()
    except (OSError, subprocess.SubprocessError, UnicodeError):
        return set()
    written = {d for d, text in texts.items() if text in scripts}
    if len(ids) != len(paths):
        return written
    return written | {d for d, blob in zip(paths, ids) if blob in blobs}


def found(folder: pathlib.Path, checkout: pathlib.Path | None = None,
          runner: Runner = subprocess.run,
          clock: Callable[[], float] = time.monotonic,
          limit_s: float = TIME_LIMIT_S) -> str | None:
    """The first hand-made file in `folder`, UNREADABLE, or None when it holds none."""
    deadline = clock() + min(limit_s, TIME_LIMIT_S)

    def remaining() -> float:
        return deadline - clock()

    documents = _documents(folder, remaining)
    if documents is None:
        return UNREADABLE
    if not documents:
        return None
    named = _named_by_build(folder, documents)
    left = [d for d in documents if d not in named]
    tracked = _tracked(folder, left, checkout, runner, remaining)
    return next((d for d in left if d not in tracked), None)


def main(argv: list[str]) -> int:
    if len(argv) not in (1, 2):
        print("usage: build_hand_made.py FOLDER [CHECKOUT]", file=sys.stderr)
        return 2
    folder = pathlib.Path(argv[0]).absolute()
    hand = found(folder, pathlib.Path(argv[1]) if len(argv) == 2 else None)
    if hand is None:
        return 0
    print(hand)
    return 2 if hand == UNREADABLE else 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
