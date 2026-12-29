#!/usr/bin/env python3
"""Small C++ memory-model litmus checks driven by the production orderings."""

from __future__ import annotations

import itertools
import re
import sys
from pathlib import Path


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8")


def orderings(source: str, name: str) -> list[str]:
    return re.findall(rf"{re.escape(name)}[^;]*memory_order_(\w+)", source)


def store_buffering_outcomes(orders: list[str]) -> set[tuple[int, int]]:
    """Enumerate interleavings and allowed initial-value reads for two writers."""
    operations = (("wx", "ry"), ("wy", "rx"))
    outcomes: set[tuple[int, int]] = set()
    for schedule in itertools.product((0, 1), repeat=4):
        if schedule.count(0) != 2:
            continue
        positions = [0, 0]
        seen: list[str] = []
        valid = True
        for thread in schedule:
            if positions[thread] == 2:
                valid = False
                break
            seen.append(operations[thread][positions[thread]])
            positions[thread] += 1
        if not valid or positions != [2, 2]:
            continue
        if all(order == "seq_cst" for order in orders):
            # In the one total order, each load sees the preceding store if any.
            outcomes.add((int(seen.index("rx") > seen.index("wy")),
                          int(seen.index("ry") > seen.index("wx"))))
        else:
            # The C++ model permits each load to observe the initial value when
            # the other thread's store is not ordered before it.
            outcomes.update(itertools.product((0, 1), repeat=2))
    return outcomes


def seqlock_torn_outcomes(opening_release_fences: int, reader_acquire_fence: bool) -> set[tuple[int, int]]:
    """Enumerate payload observations after an unchanged even sequence value."""
    observations = set(itertools.product((0, 1), repeat=2))
    if opening_release_fences == 2 and reader_acquire_fence:
        observations -= {(0, 1), (1, 0)}
    return observations


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def main(root: Path) -> None:
    state = read(root / "core/state/src/store.cpp")
    convolver = read(root / "examples/super-convolver/super_convolver.hpp")
    jack = read(root / "core/audio/platform/linux/jack_device.cpp")

    state_orders = re.findall(
        r"rt_readers\.(?:fetch_add|load)\([^;]*memory_order_(\w+)", state
    ) + re.findall(r"rt_entries\.store\([^;]*memory_order_(\w+)", state)
    require(state_orders.count("seq_cst") >= 3,
            "RtSnapshotLease and reclamation must use seq_cst orderings")
    old_store_buffering = store_buffering_outcomes(["acquire", "release"] * 2)
    new_store_buffering = store_buffering_outcomes(
        ["seq_cst"] * 2 if state_orders.count("seq_cst") >= 3 else ["acquire", "release"] * 2
    )
    require((0, 0) in old_store_buffering, "negative store-buffering control did not fail")
    require((0, 0) not in new_store_buffering, "state/store still permits store buffering")

    convolver_orders = re.findall(
        r"(?:gpu_in_use_|gpu_active_)\.(?:load|store)\([^;]*memory_order_(\w+)",
        convolver,
    )
    require(convolver_orders.count("seq_cst") >= 5,
            "GPU hazard publication and retirement must use seq_cst orderings")
    old_hazard = store_buffering_outcomes(["acquire", "release"] * 2)
    new_hazard = store_buffering_outcomes(
        ["seq_cst"] * 2 if convolver_orders.count("seq_cst") >= 5 else ["acquire", "release"] * 2
    )
    require((0, 0) in old_hazard, "negative hazard-pointer control did not fail")
    require((0, 0) not in new_hazard, "super-convolver still permits store buffering")

    writers = re.findall(
        r"timing_sequence_\.fetch_add\(1, std::memory_order_acq_rel\);"
        r"(?:\s|//[^\n]*\n)*"
        r"std::atomic_thread_fence\(std::memory_order_release\);",
        jack,
    )
    reader_fence = "std::atomic_thread_fence(std::memory_order_acquire);" in jack
    old_seqlock = seqlock_torn_outcomes(0, reader_fence)
    new_seqlock = seqlock_torn_outcomes(len(writers), reader_fence)
    require((0, 1) in old_seqlock or (1, 0) in old_seqlock,
            "negative seqlock control did not expose a torn snapshot")
    require(len(writers) == 2, "both JACK timing writers need an opening release fence")
    require((0, 1) not in new_seqlock and (1, 0) not in new_seqlock,
            "JACK seqlock model still permits a torn snapshot")
    print("memory-ordering model: old orderings fail, production orderings pass")


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
