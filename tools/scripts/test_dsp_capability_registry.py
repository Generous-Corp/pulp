#!/usr/bin/env python3
"""Check catalog discovery and the generated Forge DSP capability map."""

from __future__ import annotations

import importlib.util
import json
import pathlib


ROOT = pathlib.Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/scripts/dsp_capability_registry.py"
IMPLEMENTATION = ROOT / "core/host/src/forge_dynamics_catalog.cpp"
DESCRIPTOR = ROOT / "core/host/include/pulp/host/detail/forge_dynamics_catalog_descriptor.hpp"
assert IMPLEMENTATION.is_file()
assert DESCRIPTOR.is_file()
spec = importlib.util.spec_from_file_location("dsp_capability_registry", SCRIPT)
assert spec and spec.loader
registry = importlib.util.module_from_spec(spec)
spec.loader.exec_module(registry)


projection = registry.extract(ROOT)
# Check discovery independently of the extractor. A missing family would
# otherwise disappear from both sides after regenerating the snapshot. These
# globs also let the source test selector see paths read inside extract().
headers = {ROOT / c["header"] for c in projection["catalogs"]}
public = set(ROOT.glob("core/host/include/pulp/host/forge_*catalog*.hpp"))
detail = set(ROOT.glob("core/host/include/pulp/host/detail/forge_*catalog*.hpp"))
sources = {p.stem for p in ROOT.glob("core/host/src/forge_*catalog*.cpp")}
# Out-of-line factories have one row under their public header. Their
# descriptor does not need its own row.
for header in (public | detail) - headers:
    family = header.stem.removesuffix("_descriptor")
    assert header in detail and header.stem.endswith("_descriptor"), header
    assert family in sources and header.parent.parent / (family + ".hpp") in headers, header

assert len(projection["catalogs"]) == 29
assert sum(len(c["type_ids"]) for c in projection["catalogs"]) == 115
# The baked-parameter total grows whenever any catalog gains a control, so it
# is pinned to the reviewed snapshot's own count rather than a literal. That
# keeps it a cross-check of the extractor's walk (the count is summed from the
# fresh projection) without a hand edit for every new control; the per-node
# lists below stay literal where a dropped parameter would matter.
# Keep the literal path visible to the script input scanner as well.
snapshot_path = ROOT / "docs/status/dsp-capabilities.json"
assert snapshot_path == ROOT / registry.SNAPSHOT
snapshot = json.loads(snapshot_path.read_text(encoding="utf-8"))
refresh = "Run `pulp dsp capabilities --write` and review the diff."
count = sum(len(n["baked_params"]) for c in projection["catalogs"] for n in c["nodes"])
assert count == snapshot["counts"]["baked_params"], f"DSP parameter count changed. {refresh}"

delay = next(c for c in snapshot["catalogs"] if c["header"].endswith("/forge_character_delay_catalog.hpp"))
assert len(delay["type_ids"]) == 6
assert {
    "id": "kLoopHighCutHz", "min": "200.0f", "max": "20000.0f", "default": "20000.0f"
} in delay["nodes"][0]["baked_params"], "character delay loop high cut missing from snapshot"

sequencing = next(
    c for c in projection["catalogs"]
    if c["header"] == "core/host/include/pulp/host/forge_sequencing_catalog.hpp"
)
assert (ROOT / "core/host/src/forge_sequencing_catalog.cpp").is_file()
assert sequencing["nodes"][0]["factory"] == "make_stage_seq_node"
assert len(sequencing["nodes"][0]["baked_params"]) == 5

dynamics = next(
    c for c in projection["catalogs"]
    if c["header"] == "core/host/include/pulp/host/forge_dynamics_catalog.hpp"
)
expected = {
    "make_feedforward_compressor_node": [
        "kThresholdDb", "kRatio", "kKneeDb", "kAttackMs", "kReleaseMs",
        "kDetectorMode", "kRmsWindowMs", "kProgramDependent", "kMakeupDb",
        "kAutoMakeup", "kStereoLink",
    ],
    "make_node": ["kCeilingDbtp", "kReleaseMs"],
    "make_vca_compressor_node": 9,
    "make_fet_compressor_node": 8,
    "make_diode_bridge_compressor_node": 10,
}
actual = {
    node["factory"]: [param["id"].split("::")[-1] for param in node["baked_params"]]
    for node in dynamics["nodes"]
}
assert set(actual) == set(expected)
for factory, requirement in expected.items():
    assert actual[factory] == requirement if isinstance(requirement, list) else len(actual[factory]) == requirement
assert sum(map(len, actual.values())) == 40
assert not any(c["header"].endswith("forge_dynamics_catalog_descriptor.hpp") for c in projection["catalogs"])

assert projection == snapshot, f"DSP snapshot changed. {refresh}"
print("dsp capability registry dynamics regression: passed (5 factories, 40 params)")
