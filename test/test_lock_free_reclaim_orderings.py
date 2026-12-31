#!/usr/bin/env python3
"""Pin the memory orderings that three lock-free protocols depend on.

A run on real hardware cannot prove these orderings: a weaker one fails rarely,
and on some CPUs never. So this checks the source. It covers two reclamation
protocols, where a reader announces itself and then reads a pointer while a
writer changes the pointer and then looks for readers, and one sequence lock.
Weakening any one of these statements must fail here.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

SEQ = "std::memory_order_seq_cst"
STATE = "core/state/src/store.cpp"
CONVOLVER = "examples/super-convolver/super_convolver.hpp"
JACK = "core/audio/platform/linux/jack_device.cpp"
OPEN = ("timing_sequence_.fetch_add(1, std::memory_order_acq_rel); "
        "std::atomic_thread_fence(std::memory_order_release);")

#: File, statements in the order they appear, how often they appear, and why.
REQUIRED = (
    (STATE, f"registry.rt_readers.fetch_add(1, {SEQ}); entries = registry.rt_entries.load({SEQ});", 1,
     "a reader announces itself before it reads the snapshot pointer"),
    (STATE, f"if (rt_readers.load({SEQ}) == 0)", 1, "a writer looks for readers after it changed the pointer"),
    (STATE, f"rt_entries.store(rt_raw, {SEQ});", 1, "a writer changes the pointer before it looks for readers"),
    (CONVOLVER, f"gpu_in_use_.store(tp, {SEQ}); gpu_audio::GpuAudioTransport* again = gpu_active_.load({SEQ});", 1,
     "the audio thread announces the transport before it checks it again"),
    (CONVOLVER, f"in_use = gpu_in_use_.load({SEQ});", 1, "the worker reads the announcement after it cleared the pointer"),
    (CONVOLVER, f"gpu_active_.store(nullptr, {SEQ});", 2, "the worker clears the pointer before it reads the announcement"),
    (JACK, OPEN, 2, "a writer marks the timing as changing before it changes it"),
    (JACK, "std::atomic_thread_fence(std::memory_order_acquire); "
           "const auto after = timing_sequence_.load(std::memory_order_acquire);", 1,
     "a reader has read the timing before it checks the sequence again"),
)


def code(text: str) -> str:
    """`text` without line comments and with single spaces."""
    return re.sub(r"\s+", " ", re.sub(r"//[^\n]*", "", text))


def problems(sources: dict[str, str]) -> list[str]:
    return [f"{path}: {why}; expected {count} of: {statement}"
            for path, statement, count, why in REQUIRED
            if code(sources[path]).count(statement) != count]


def main(root: Path) -> int:
    sources = {path: (root / path).read_text(encoding="utf-8") for path in (STATE, CONVOLVER, JACK)}
    found = problems(sources)
    # Control: weakening any one ordering or removing any one fence is noticed.
    for path, statement, _, _ in REQUIRED:
        body = code(sources[path])
        for match in re.finditer(r"std::memory_order_seq_cst|std::atomic_thread_fence\([^)]*\);", statement):
            weak = "std::memory_order_acq_rel" if match[0] == SEQ else ""
            changed = statement[:match.start()] + weak + statement[match.end():]
            if statement in body and not problems({**sources, path: body.replace(statement, changed, 1)}):
                found.append(f"{path}: the check does not notice: {changed}")
    print("\n".join(found) or "the orderings of the three lock-free protocols are in place")
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main(Path(sys.argv[1]).resolve()))
