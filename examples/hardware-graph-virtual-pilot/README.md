# Hardware graph virtual pilot

This installed-SDK consumer proves the reviewed Phase 2 virtual hardware seam
without opening a physical port. `SignalGraph` injects an exact MIDI note on
channel 2 into an in-process virtual responder. The responder returns a
deterministic stereo signal, which is routed through a two-channel
`RealtimeSampleRecorder`, published with `publish_completed_recording_to_slot`,
and replayed through `LoopPlaybackCursor`.

Build it against the Release SDK produced from this checkout:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH=/absolute/path/to/pulp-sdk
cmake --build build --target pulp-hardware-graph-virtual-pilot
ctest --test-dir build --output-on-failure --no-tests=error
```

The positive test renders 64 frames under 32/32 and 17/47 callback
partitions, checks both stereo channels against an independent oracle, then
publishes and replays the capture from a sample slot. The planted control sends
the same note on channel 1. It must produce silence and print the exact
`HARDWARE PILOT planted defect detected: wrong-route` marker.

This is virtual offline evidence. It does not claim physical MIDI ownership,
device identity, hardware latency, DAW routing, or realtime deadline proof.
