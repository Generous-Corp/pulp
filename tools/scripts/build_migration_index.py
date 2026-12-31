#!/usr/bin/env python3
"""Generate `migration_index.cpp` from the `docs/migrations/*.md` tree.

Migration-note code generation for #548 (parent #499).

Each migration doc is a Markdown file with a TOML frontmatter block:

    ---
    version = "0.27.0"
    breaking = true
    applies_if = "cli_version_from < 0.27.0 && cli_version_to >= 0.27.0"
    summary = "CLI config file moved from ~/.pulp/config to ~/.pulp/config.toml"
    ---

    ## Breaking changes
    - ...

The script scans every ``docs/migrations/*.md`` except ``README.md``,
parses the frontmatter, and emits a compile-time ``MigrationEntry`` table
keyed off ``version``. The resulting ``tools/cli/migration_index.cpp`` is
compiled into ``pulp-cli`` so upgrade notes never need a network fetch
or a filesystem scan at runtime.

Run by CMake at configure time (see ``tools/cli/CMakeLists.txt``). Also
usable standalone for local iteration / tests:

    python3 tools/scripts/build_migration_index.py \
        --docs-dir docs/migrations \
        --out tools/cli/migration_index.cpp

The output is deterministic — entries are sorted by parsed semver so
running the script twice with the same input always yields byte-identical
output. This matters because CMake's ``configure_file`` downstream build
caches are keyed off the file contents.

The parser is deliberately minimal — only the fields we actually use
are recognized. Anything else in the frontmatter is preserved verbatim
in the generated file as a comment so reviewers can see what was
dropped.
"""

from __future__ import annotations

import argparse
import pathlib
import re
import sys
from dataclasses import dataclass, field
from typing import Iterable


SUPPORTED_FIELDS = {"version", "breaking", "applies_if", "summary"}


@dataclass
class Entry:
    version: str
    breaking: bool
    applies_if: str
    summary: str
    body: str
    source_path: pathlib.Path
    extra: dict = field(default_factory=dict)


# ── Tiny TOML frontmatter parser ────────────────────────────────────────────
#
# Intentionally NOT a full TOML parser — we support the exact shapes the
# schema doc advertises:
#
#     key = "string value"
#     key = true | false
#
# Quotes are mandatory for strings. Bare-string values are rejected so
# we never silently accept a typo like `version = 0.27.0` (which TOML
# would treat as a float). Comments (`# ...`) and blank lines are
# ignored. Arrays / inline tables / multi-line strings are not
# supported; if one sneaks in, the script exits non-zero with a
# pointer to the offending file.


def _parse_toml_frontmatter(text: str, source: pathlib.Path) -> dict:
    out: dict = {}
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        if "=" not in line:
            _fatal(source, f"expected `key = value`, got: {raw_line!r}")
        key, _, value = line.partition("=")
        key = key.strip()
        value = value.strip()

        # Strip trailing comment (but NOT `#` inside a quoted string).
        if value.startswith('"'):
            # Find closing quote respecting backslash escapes.
            end = 1
            while end < len(value):
                if value[end] == "\\" and end + 1 < len(value):
                    end += 2
                    continue
                if value[end] == '"':
                    end += 1
                    break
                end += 1
            else:
                _fatal(source, f"unterminated string on line: {raw_line!r}")
            # Anything after the closing quote (other than whitespace + comment) is an error.
            trailing = value[end:].lstrip()
            if trailing and not trailing.startswith("#"):
                _fatal(source, f"trailing content after string: {raw_line!r}")
            parsed = _unescape(value[1:end - 1])
            out[key] = parsed
            continue

        # Non-quoted value: bool or error.
        comment_idx = value.find("#")
        if comment_idx >= 0:
            value = value[:comment_idx].rstrip()
        if value == "true":
            out[key] = True
        elif value == "false":
            out[key] = False
        else:
            _fatal(source,
                   f"unsupported value shape for key {key!r}: {raw_line!r}. "
                   "Strings must be double-quoted; booleans are true|false.")
    return out


def _unescape(s: str) -> str:
    out = []
    i = 0
    while i < len(s):
        c = s[i]
        if c == "\\" and i + 1 < len(s):
            nxt = s[i + 1]
            if nxt == "n":      out.append("\n")
            elif nxt == "t":    out.append("\t")
            elif nxt == "r":    out.append("\r")
            elif nxt == "\\":   out.append("\\")
            elif nxt == '"':    out.append('"')
            else:
                out.append(c)
                out.append(nxt)
            i += 2
        else:
            out.append(c)
            i += 1
    return "".join(out)


def _fatal(source: pathlib.Path, msg: str) -> None:
    sys.stderr.write(f"build_migration_index: {source}: {msg}\n")
    sys.exit(2)


# ── Entry discovery ─────────────────────────────────────────────────────────


FRONTMATTER_RE = re.compile(r"^---\s*\n(.*?)\n---\s*\n?(.*)$", re.DOTALL)


def load_entry(path: pathlib.Path) -> Entry:
    raw = path.read_text(encoding="utf-8")
    m = FRONTMATTER_RE.match(raw)
    if not m:
        _fatal(path, "missing or malformed TOML frontmatter block "
                     "(expected `---\\n...\\n---`)")
    frontmatter = _parse_toml_frontmatter(m.group(1), path)
    body = m.group(2).lstrip("\n")

    if "version" not in frontmatter:
        _fatal(path, "frontmatter missing required `version` field")
    version = frontmatter["version"]
    if not isinstance(version, str):
        _fatal(path, f"`version` must be a string, got {type(version).__name__}")
    # Reject non-semver `version` strings up front so typos like
    # `version = "0.29"` or `version = "abc"` fail the build instead of
    # sorting as (0,0,0) and silently disappearing from the runtime
    # hop-filter (which parses the same semver at load time and drops
    # anything it can't parse). Every migration doc must pin a real
    # released version to be discoverable by `pulp upgrade migration-notes`.
    if not SEMVER_RE.match(version):
        _fatal(
            path,
            f"`version` must be semver (X.Y.Z), got {version!r}. "
            "Examples: \"0.27.0\", \"1.2.3\", \"v0.30.0\".",
        )

    # Types must match the schema. `bool("false")` is True — accepting
    # strings for a boolean field would silently flip migration notes
    # to breaking in shipped CLI output; accepting ints for string
    # fields would stringify "42" into the summary. Fail fast instead.
    breaking_raw = frontmatter.get("breaking", False)
    if not isinstance(breaking_raw, bool):
        _fatal(
            path,
            f"`breaking` must be a boolean (true|false), got "
            f"{type(breaking_raw).__name__}: {breaking_raw!r}.",
        )
    for key in ("applies_if", "summary"):
        if key in frontmatter and not isinstance(frontmatter[key], str):
            _fatal(
                path,
                f"`{key}` must be a double-quoted string, got "
                f"{type(frontmatter[key]).__name__}: {frontmatter[key]!r}.",
            )

    extra = {k: v for k, v in frontmatter.items() if k not in SUPPORTED_FIELDS}
    if extra:
        # Not fatal — just noted in the generated file header.
        pass

    return Entry(
        version=version,
        breaking=breaking_raw,
        applies_if=frontmatter.get("applies_if", ""),
        summary=frontmatter.get("summary", ""),
        body=body,
        source_path=path,
        extra=extra,
    )


# Notes for a change that has not been released yet. Their author cannot know
# the version: version-at-land assigns it after the change lands, so a note
# keyed to a guessed version goes stale whenever another release lands first.
# An unreleased note carries no `version` or `applies_if`; the bump commit
# folds it into `v<assigned>.md` (tools/scripts/fold_migration_notes.py), which
# is the first point at which the version exists. Until then it is validated
# here but not emitted, because no released CLI can be upgraded to it.
UNRELEASED_DIRNAME = "unreleased"
UNRELEASED_FORBIDDEN_FIELDS = ("version", "applies_if")


@dataclass
class UnreleasedNote:
    breaking: bool
    summary: str
    body: str
    source_path: pathlib.Path


def load_unreleased(path: pathlib.Path) -> UnreleasedNote:
    raw = path.read_text(encoding="utf-8")
    m = FRONTMATTER_RE.match(raw)
    if not m:
        _fatal(path, "missing or malformed TOML frontmatter block "
                     "(expected `---\\n...\\n---`)")
    frontmatter = _parse_toml_frontmatter(m.group(1), path)
    for key in UNRELEASED_FORBIDDEN_FIELDS:
        if key in frontmatter:
            _fatal(path, f"an unreleased note must not set `{key}`: the version is "
                         "assigned when the change is released, and the release step "
                         "writes both fields when it folds this note into vX.Y.Z.md")
    unknown = sorted(k for k in frontmatter if k not in SUPPORTED_FIELDS)
    if unknown:
        _fatal(path, f"unsupported frontmatter field(s) {unknown}; an unreleased note "
                     "takes only `breaking` and `summary`")
    breaking = frontmatter.get("breaking", False)
    if not isinstance(breaking, bool):
        _fatal(path, f"`breaking` must be a boolean (true|false), got {breaking!r}.")
    summary = frontmatter.get("summary", "")
    if not isinstance(summary, str) or not summary.strip():
        _fatal(path, "`summary` is required: it is the line `pulp upgrade --notes` prints")
    if "\n" in summary:
        _fatal(path, "`summary` must be one line")
    body = m.group(2).strip("\n")
    if not body.strip():
        _fatal(path, "the note has no body; say what breaks and how to migrate")
    return UnreleasedNote(breaking=breaking, summary=summary.strip(), body=body,
                          source_path=path)


def load_unreleased_dir(directory: pathlib.Path) -> list[UnreleasedNote]:
    """Every unreleased note in ``directory``, in file-name order."""
    if not directory.is_dir():
        return []
    return [load_unreleased(md) for md in sorted(directory.glob("*.md"))
            if md.name.lower() != "readme.md"]


SEMVER_RE = re.compile(r"^v?(\d+)\.(\d+)\.(\d+)(?:[.\-+].*)?$")


def semver_key(version: str) -> tuple[int, int, int]:
    m = SEMVER_RE.match(version)
    if not m:
        return (0, 0, 0)
    return (int(m.group(1)), int(m.group(2)), int(m.group(3)))


# ── applies_if: the same mini-language the CLI evaluates ────────────────────
#
# expr := and ("||" and)* ; and := cmp ("&&" cmp)* ;
# cmp  := ident op version | "(" expr ")"
# ident := cli_version_from | cli_version_to ; op := < <= > >= == !=
# The runtime treats anything else as "never applies", so a note whose
# expression does not parse would silently never be shown.

_TOKEN_RE = re.compile(r"\s*(\(|\)|&&|\|\||<=|>=|==|!=|<|>|[vV]?\d+\.\d+\.\d+|[A-Za-z_]\w*)")


class AppliesIfError(ValueError):
    pass


def _tokens(expr: str) -> list[str]:
    out, pos = [], 0
    while pos < len(expr):
        if expr[pos:].strip() == "":
            break
        m = _TOKEN_RE.match(expr, pos)
        if not m:
            raise AppliesIfError(f"unexpected text at {expr[pos:]!r}")
        out.append(m.group(1))
        pos = m.end()
    return out


def evaluate_applies_if(expr: str, version_from: str, version_to: str) -> bool:
    """Evaluate `expr` for one upgrade hop; raises AppliesIfError when it
    does not parse (the runtime would then never apply the note)."""
    toks = _tokens(expr)
    pos = 0
    values = {"cli_version_from": semver_key(version_from), "cli_version_to": semver_key(version_to)}
    ops = {"<": lambda a, b: a < b, "<=": lambda a, b: a <= b, ">": lambda a, b: a > b,
           ">=": lambda a, b: a >= b, "==": lambda a, b: a == b, "!=": lambda a, b: a != b}

    def peek():
        return toks[pos] if pos < len(toks) else None

    def take():
        nonlocal pos
        if pos >= len(toks):
            raise AppliesIfError("unexpected end of expression")
        pos += 1
        return toks[pos - 1]

    def parse_or():
        value = parse_and()
        while peek() == "||":
            take()
            rhs = parse_and()
            value = value or rhs
        return value

    def parse_and():
        value = parse_cmp()
        while peek() == "&&":
            take()
            rhs = parse_cmp()
            value = value and rhs
        return value

    def parse_cmp():
        tok = take()
        if tok == "(":
            value = parse_or()
            if take() != ")":
                raise AppliesIfError("missing ')'")
            return value
        if tok not in values:
            raise AppliesIfError(f"unknown identifier {tok!r}")
        op = take()
        if op not in ops:
            raise AppliesIfError(f"unknown operator {op!r}")
        ver = take()
        if not SEMVER_RE.match(ver):
            raise AppliesIfError(f"not a version: {ver!r}")
        return ops[op](values[tok], semver_key(ver))

    value = parse_or()
    if pos != len(toks):
        raise AppliesIfError(f"trailing tokens {toks[pos:]!r}")
    return value


def _predecessor(version: str) -> str:
    major, minor, patch = semver_key(version)
    if patch:
        return f"{major}.{minor}.{patch - 1}"
    if minor:
        return f"{major}.{minor - 1}.999999"
    return f"{max(major - 1, 0)}.999999.999999"


FILENAME_VERSION_RE = re.compile(r"^v?(\d+\.\d+\.\d+)$")

# The only `applies_if` a note may carry: the half-open interval of hops that
# cross its own version. Probing an expression at a few hops cannot prove it
# selects nothing else (an `||` arm can add any unrelated range), so the shape
# is fixed instead.
CANONICAL_APPLIES_IF_RE = re.compile(
    r"^\s*cli_version_from\s*<\s*(\d+\.\d+\.\d+)\s*&&\s*"
    r"cli_version_to\s*>=\s*(\d+\.\d+\.\d+)\s*$")


def check_entry_consistency(entry: "Entry") -> None:
    """A note must describe the release it is filed under. Two ways it can
    silently not: a `vX.Y.Z.md` file whose `version` names another release,
    and an `applies_if` that does not select exactly the hops crossing that
    version (the note would show for the wrong upgrade or never). The latter
    is enforced by shape: only the canonical single interval is accepted, and
    it is still evaluated at the boundary hops as a second check."""
    path = entry.source_path
    own = semver_key(entry.version)
    name = FILENAME_VERSION_RE.match(path.stem)
    if name and semver_key(name.group(1)) != own:
        _fatal(path, f"file name says {name.group(1)} but `version` is {entry.version!r}; "
                     "rename the file or fix the version")
    if not entry.applies_if:
        return
    canonical = f"cli_version_from < {entry.version} && cli_version_to >= {entry.version}"
    shape = CANONICAL_APPLIES_IF_RE.match(entry.applies_if)
    if not shape or {shape.group(1), shape.group(2)} != {entry.version}:
        _fatal(path, f"`applies_if` must be exactly {canonical!r} (the hops crossing "
                     f"{entry.version}, and nothing else); got {entry.applies_if!r}")
    try:
        crosses = evaluate_applies_if(entry.applies_if, "0.0.0", entry.version)
        before = evaluate_applies_if(entry.applies_if, "0.0.0", _predecessor(entry.version))
    except AppliesIfError as error:
        _fatal(path, f"`applies_if` does not parse ({error}); the CLI would never show this note")
    if not crosses:
        _fatal(path, f"`applies_if` does not select an upgrade that crosses {entry.version}")
    if before:
        _fatal(path, f"`applies_if` selects an upgrade that ends before {entry.version} "
                     f"(to {_predecessor(entry.version)}); it should apply only to hops crossing {entry.version}")


# ── C++ codegen ─────────────────────────────────────────────────────────────


def _cpp_escape(s: str) -> str:
    out = []
    for c in s:
        if c == "\\":
            out.append("\\\\")
        elif c == '"':
            out.append('\\"')
        elif c == "\n":
            out.append("\\n")
        elif c == "\r":
            out.append("\\r")
        elif c == "\t":
            out.append("\\t")
        elif ord(c) < 0x20:
            out.append(f"\\x{ord(c):02x}")
        else:
            out.append(c)
    return "".join(out)


# MSVC before 14.51 rejects a string literal of more than 16380 bytes (C2026).
# The limit counts each literal before adjacent ones are joined. Same size as
# the pieces tools/cmake/PulpCppStringChunks.cmake writes.
LITERAL_CHUNK_BYTES = 4096


def _cpp_literal(s: str, indent: str) -> str:
    """`s` as C++ string literals, one per line, that the compiler joins."""
    chunks: list[list[str]] = [[]]
    size = 0
    for c in s:
        escaped = _cpp_escape(c)
        width = len(escaped.encode("utf-8"))
        if size + width > LITERAL_CHUNK_BYTES:
            chunks.append([])
            size = 0
        chunks[-1].append(escaped)
        size += width
    return f"\n{indent}".join(f'"{"".join(chunk)}"' for chunk in chunks)


HEADER = """// migration_index.cpp — GENERATED at CMake configure time.
//
// Source: tools/scripts/build_migration_index.py
// Inputs: docs/migrations/*.md
//
// DO NOT EDIT BY HAND. Re-run `cmake --build` to regenerate, or invoke
// the Python script directly for iteration:
//
//     python3 tools/scripts/build_migration_index.py \\
//         --docs-dir docs/migrations \\
//         --out tools/cli/migration_index.cpp
//
// Schema / semantics: see tools/cli/migration_index.hpp and #548.

#include "migration_index.hpp"

namespace pulp::cli::migration {

namespace {

"""

FOOTER = """}  // namespace

const MigrationEntry* const kMigrationIndex = kTable;
const std::size_t kMigrationIndexSize = sizeof(kTable) / sizeof(kTable[0]);

}  // namespace pulp::cli::migration
"""


def emit_cpp(entries: list[Entry]) -> str:
    buf: list[str] = [HEADER]
    if not entries:
        # An empty array is not valid C++; emit a 1-entry sentinel whose
        # version sorts before every real release so lookups still work.
        buf.append("// No migration docs found under docs/migrations/.\n")
        buf.append("constexpr MigrationEntry kTable[] = {\n")
        buf.append('    {"", false, "", "", ""},\n')
        buf.append("};\n\n")
        buf.append("}  // namespace\n\n")
        buf.append(
            "const MigrationEntry* const kMigrationIndex = nullptr;\n"
            "const std::size_t kMigrationIndexSize = 0;\n\n"
            "}  // namespace pulp::cli::migration\n"
        )
        return "".join(buf)

    buf.append("constexpr MigrationEntry kTable[] = {\n")
    for e in entries:
        rel = e.source_path.as_posix()
        buf.append(f'    // source: {rel}\n')
        if e.extra:
            buf.append(f'    // note: extra frontmatter keys ignored: {sorted(e.extra)}\n')
        buf.append("    {\n")
        buf.append(f'        "{_cpp_escape(e.version)}",\n')
        buf.append(f'        {"true" if e.breaking else "false"},\n')
        buf.append(f'        "{_cpp_escape(e.applies_if)}",\n')
        buf.append(f'        {_cpp_literal(e.summary, " " * 8)},\n')
        buf.append(f'        {_cpp_literal(e.body, " " * 8)},\n')
        buf.append("    },\n")
    buf.append("};\n\n")
    buf.append(FOOTER)
    return "".join(buf)


# ── CLI driver ──────────────────────────────────────────────────────────────


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--docs-dir", type=pathlib.Path, required=True,
                    help="Directory containing vX.Y.Z.md migration files.")
    ap.add_argument("--out", type=pathlib.Path, required=True,
                    help="Path to write the generated migration_index.cpp.")
    args = ap.parse_args(argv)

    docs_dir: pathlib.Path = args.docs_dir
    if not docs_dir.is_dir():
        sys.stderr.write(f"build_migration_index: docs dir not found: {docs_dir}\n")
        return 2

    entries: list[Entry] = []
    for md in sorted(docs_dir.glob("*.md")):
        if md.name.lower() == "readme.md":
            continue
        entry = load_entry(md)
        check_entry_consistency(entry)
        entries.append(entry)

    entries.sort(key=lambda e: semver_key(e.version))

    # Validated so a malformed note fails its own pull request, not the bump
    # commit that folds it; not emitted, because no release carries it yet.
    load_unreleased_dir(docs_dir / UNRELEASED_DIRNAME)

    # Detect duplicate versions — they would silently shadow each other.
    seen: dict[str, pathlib.Path] = {}
    for e in entries:
        if e.version in seen:
            _fatal(e.source_path,
                   f"duplicate `version = {e.version!r}` already defined in "
                   f"{seen[e.version]}")
        seen[e.version] = e.source_path

    generated = emit_cpp(entries)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    # Only rewrite when the content actually changes so CMake avoids
    # spurious recompiles on no-op reconfigures.
    old = args.out.read_text(encoding="utf-8") if args.out.exists() else ""
    if old != generated:
        args.out.write_text(generated, encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
