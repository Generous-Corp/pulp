#!/usr/bin/env python3
"""Candidate quarantine and canonical-claim dedupe controls."""
import copy
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import idiom_check  # noqa: E402
import knowledge  # noqa: E402


def main() -> int:
    bad = 0
    admitted = knowledge.load()
    all_entries = knowledge.load(include_candidates=True)
    candidate = all_entries.get("post-multiplier-low-pass")
    if "post-multiplier-low-pass" in admitted or not candidate:
        print("  WRONG  candidate guidance is not quarantined from generation")
        bad += 1
    else:
        print("  ok     candidate guidance is absent from the generation loader")

    problems = knowledge.problems(all_entries, idiom_check.load_idioms())
    if problems:
        print(f"  WRONG  admission metadata failed lint: {problems[:3]}")
        bad += 1
    else:
        print("  ok     canonical locator and canonical claim fingerprint pass lint")

    duplicate = copy.deepcopy(all_entries)
    clone = copy.deepcopy(candidate)
    clone["id"] = "duplicate-claim"
    clone["evidence"][0]["page"] = 231
    clone["anchor"]["page"] = 231
    duplicate[clone["id"]] = clone
    got = knowledge.problems(duplicate, idiom_check.load_idioms())
    if not any("duplicates the canonical semantic identity" in problem for problem in got):
        print("  WRONG  a duplicate guidance row escaped canonical dedupe")
        bad += 1
    else:
        print("  ok     semantic duplicates attach evidence to one row despite wording")

    with tempfile.TemporaryDirectory() as tmp:
        repeated = copy.deepcopy(candidate)
        repeated["status"] = "admitted"
        with open(os.path.join(tmp, "a.json"), "w") as out:
            json.dump({"entries": [repeated, repeated]}, out)
        try:
            knowledge.load(tmp)
        except ValueError as exc:
            if "duplicate knowledge id" in str(exc):
                print("  ok     duplicate ids fail before generation can overwrite one")
            else:
                print(f"  WRONG  duplicate id failed for the wrong reason: {exc}")
                bad += 1
        else:
            print("  WRONG  duplicate ids collapsed before validation")
            bad += 1

    broken = copy.deepcopy(all_entries)
    broken["post-multiplier-low-pass"]["canonical_claim_fingerprint"] = "0" * 64
    got = knowledge.problems(broken, idiom_check.load_idioms())
    if not any("does not match its canonical claim" in problem for problem in got):
        print("  WRONG  a stale canonical claim fingerprint escaped lint")
        bad += 1
    else:
        print("  ok     canonical claim edits require a new fingerprint")
    # Run the long word out of process. A quadratic regexp can otherwise
    # block the interpreter and still return the right answers eventually.
    try:
        result = subprocess.run([sys.executable, os.path.abspath(__file__),
                                 "--long-token"], timeout=5)
        bad += int(result.returncode != 0)
    except subprocess.TimeoutExpired:
        print("  WRONG  recipe lookup exceeded 5 seconds on one long word")
        bad += 1
    return 1 if bad else 0


def long_token_probe() -> int:
    # Long prose and qualified module names can occur in the same
    # request. Only independent musical words should select a recipe.
    recipe = {"id": "core", "kind": "settings", "names": ["core"]}
    words = "a" * 100000 + " @Core/AudioInterface2 Core/Notes"
    if (knowledge.for_prompt(words, {"core": recipe}) or
            knowledge.for_prompt(words + " core", {"core": recipe}) != [recipe]):
        print("  WRONG  a qualified Rack name affected recipe selection")
        return 1
    print("  ok     only unqualified musical words select recipes")
    return 0


if __name__ == "__main__":
    raise SystemExit(long_token_probe() if sys.argv[1:] == ["--long-token"] else main())
