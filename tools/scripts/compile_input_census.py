#!/usr/bin/env python3
"""Shadow census: which targets kept the same compile inputs between two builds.

Reads two existing reuse records (tools/ci/reuse_record.py): each one's
`codemodel-<sha>.json` and `object-deps-<sha>.json`. It reads git trees for
both commits (`git ls-tree`) and builds nothing. For every target, the verdict is:

  same     every object's source and every in-tree header it read (Ninja's
           recorded deps, from either build) has the same git blob at both
           commits, and the codemodel `compile` and `generated` parts match;
  changed  any of those differs;
  unknown  an object has no recorded deps in either build, is STALE, or its
           source is not a tracked file at both commits.

The label is "same compile inputs (recorded object deps)". It is shadow only:
nothing reads this output to skip a build or a test.

    compile_input_census.py --repo . --base-record DIR --head-record DIR [--out F]
"""
from __future__ import annotations

import argparse
import json
import os
import posixpath
import subprocess
import sys
from pathlib import Path

SCHEMA = "pulp-compile-input-census/v1"
LABEL = "same compile inputs (recorded object deps)"
DEPS_SCHEMA = "pulp-object-deps/v1"
MARK = "/CMakeFiles/"


class CensusError(RuntimeError):
    pass


def _one(record: Path, prefix: str) -> dict:
    files = sorted(record.glob(f"{prefix}-*.json"))
    if len(files) != 1:
        raise CensusError(f"{record}: expected one {prefix}-<sha>.json, found {len(files)}")
    return json.loads(files[0].read_text(encoding="utf-8"))


def load_record(record: Path) -> dict:
    job = json.loads((record / "job.json").read_text(encoding="utf-8"))
    deps = _one(record, "object-deps")
    if deps.get("schema") != DEPS_SCHEMA:
        raise CensusError(f"{record}: object deps schema {deps.get('schema')!r}")
    return {"sha": job.get("merge_sha") or job.get("head_sha"), "codemodel": _one(record, "codemodel"),
            "deps": deps}


def object_target(obj: str) -> str | None:
    """`<build>/core/x/CMakeFiles/pulp-x.dir/src/a.cpp.o` -> `pulp-x`."""
    if MARK not in obj:
        return None
    rest = obj.split(MARK, 1)[1]
    name, sep, _ = rest.partition(".dir/")
    return name if sep else None


def object_source(obj: str, tracked) -> tuple[str | None, str]:
    """(the tracked source path CMake compiled into `obj`, why not).

    CMake names an object after its source path relative to the target's
    SOURCE directory, spelling `..` as `__`; the object sits under the BINARY
    directory, which usually mirrors the source one but need not (an
    add_subdirectory with an explicit binary dir). The mirrored path wins when
    it is tracked; otherwise the binary directory's ancestors are tried, and
    a path counts only when exactly one candidate is a tracked file at both
    commits."""
    if not obj.startswith("<build>/") or MARK not in obj:
        return None, "not a CMake object"
    directory, rest = obj[len("<build>"):].split(MARK, 1)
    directory = directory.strip("/")
    if directory == "_deps" or directory.startswith("_deps/"):
        return None, "FetchContent source (moves only with a pin)"
    rel = rest.partition(".dir/")[2]
    if not rel.endswith(".o"):
        return None, "not a CMake object"
    rel = "/".join(".." if part == "__" else part for part in rel[:-2].split("/"))
    if "fetchcontent-src/" in rel or not rel.startswith("..") and rel.split("/", 1)[0] in ("Users", "opt", "private", "Volumes"):
        return None, "FetchContent source (moves only with a pin)"
    exact = posixpath.normpath(posixpath.join(directory, rel) if directory else rel)
    if not exact.startswith("../") and exact != ".." and tracked(exact):
        return exact, ""
    parts = directory.split("/") if directory else []
    stripped = rel
    while stripped.startswith("../"):
        stripped = stripped[3:]
    found = set()
    for depth in range(len(parts), -1, -1):
        for candidate in {rel, stripped}:
            path = posixpath.normpath(posixpath.join(*parts[:depth], candidate) if depth else candidate)
            if not path.startswith("../") and path != ".." and tracked(path):
                found.add(path)
    if len(found) == 1:
        return found.pop(), ""
    if found:
        return None, "source path is ambiguous"
    if "external/" in rel:
        return None, "untracked external SDK source"
    return None, "source not tracked (generated or outside the checkout)"


def tree_blobs(repo: Path, sha: str) -> dict[str, str]:
    out = subprocess.run(["git", "-C", str(repo), "ls-tree", "-r", "-z", "--full-tree", sha],
                         check=True, capture_output=True, text=True, encoding="utf-8").stdout
    blobs = {}
    for entry in filter(None, out.split("\0")):
        meta, path = entry.split("\t", 1)
        kind, oid = meta.split()[1:3]
        if kind == "blob":
            blobs[path] = oid
    return blobs


def _objects_by_target(deps: dict) -> dict[str, dict[str, list[str] | None]]:
    headers, stale = deps.get("headers") or [], set(deps.get("stale") or [])
    out: dict[str, dict[str, list[str] | None]] = {}
    for obj, idx in (deps.get("objects") or {}).items():
        target = object_target(obj)
        if target is None:
            continue
        out.setdefault(target, {})[obj] = None if obj in stale else [headers[i] for i in idx]
    return out


def census(base: dict, head: dict, base_blobs: dict[str, str], head_blobs: dict[str, str]) -> dict:
    base_objs, head_objs = _objects_by_target(base["deps"]), _objects_by_target(head["deps"])
    base_targets = base["codemodel"].get("targets") or {}
    rows: dict[str, dict] = {}
    head_targets = head["codemodel"].get("targets") or {}
    for name in sorted(set(head_targets) | set(base_targets)):
        target = head_targets.get(name) or {}
        objects = set(base_objs.get(name, {})) | set(head_objs.get(name, {}))
        if not objects:
            continue  # compiles nothing in either build (utility, interface, imported)
        reasons: list[str] = []
        paths: set[str] = set()
        for obj in sorted(objects):
            recorded = [side.get(name, {}).get(obj) for side in (base_objs, head_objs)
                        if obj in side.get(name, {})]
            if any(r is None for r in recorded):
                reasons.append(f"stale deps: {obj}")
                continue
            src, why = object_source(obj, lambda p: p in base_blobs and p in head_blobs)
            if src is None:
                reasons.append(f"{why}: {obj}")
                continue
            paths.add(src)
            for deps in recorded:
                paths.update(h[len("<src>/"):] for h in deps if h.startswith("<src>/"))
        missing = [o for o in objects if o not in base_objs.get(name, {}) or o not in head_objs.get(name, {})]
        if missing:
            reasons.append(f"{len(missing)} object(s) recorded in only one build")
        if reasons:
            rows[name] = {"verdict": "unknown", "reasons": reasons[:3]}
            continue
        moved = sorted(p for p in paths if base_blobs.get(p) != head_blobs.get(p))
        old = base_targets.get(name) or {}
        parts = [p for p in ("compile", "generated") if old.get(p) != target.get(p)]
        rows[name] = {"verdict": "changed" if moved or parts else "same", "inputs": len(paths),
                      "changed_inputs": moved[:5], "changed_parts": parts,
                      "commit_bound": bool(target.get("commit_bound") or old.get("commit_bound"))}
    why_unknown: dict[str, int] = {}
    for r in rows.values():
        if r["verdict"] == "unknown":
            key = r["reasons"][0].split(": <build>")[0]
            why_unknown[key] = why_unknown.get(key, 0) + 1
    counts = {v: sum(1 for r in rows.values() if r["verdict"] == v) for v in ("same", "changed", "unknown")}
    return {"schema": SCHEMA, "label": LABEL, "shadow": True, "base_sha": base["sha"], "head_sha": head["sha"],
            "scope": "each target's own objects; the libraries it links are not part of its verdict",
            "targets_compiled": len(rows), **counts,
            # Targets that embed the commit change on every pair by design.
            "changed_commit_bound": sum(1 for r in rows.values()
                                        if r["verdict"] == "changed" and r.get("commit_bound")),
            "coverage": f"{counts['same'] + counts['changed']}/{len(rows)} targets with recorded deps",
            "unknown_by_reason": dict(sorted(why_unknown.items())),
            "header_blind_spot": {"unknown_targets": counts["unknown"],
                                  "note": "headers are known only through Ninja's recorded deps; a target "
                                          "with an object whose deps or source are not recorded is unknown, "
                                          "never same"},
            "targets": rows}


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--repo", type=Path, default=Path("."))
    ap.add_argument("--base-record", type=Path, required=True)
    ap.add_argument("--head-record", type=Path, required=True)
    ap.add_argument("--out", type=Path)
    a = ap.parse_args(argv)
    try:
        base, head = load_record(a.base_record), load_record(a.head_record)
        doc = census(base, head, tree_blobs(a.repo, base["sha"]), tree_blobs(a.repo, head["sha"]))
    except (CensusError, OSError, ValueError, subprocess.CalledProcessError) as exc:
        print(f"compile-input-census: {exc}", file=sys.stderr)
        return 2
    text = json.dumps(doc, indent=1, sort_keys=True)
    (a.out.write_text(text + "\n", encoding="utf-8") if a.out else print(text))
    print(f"compile-input-census: {LABEL}: same {doc['same']}, changed {doc['changed']}, "
          f"unknown {doc['unknown']}; coverage {doc['coverage']}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
