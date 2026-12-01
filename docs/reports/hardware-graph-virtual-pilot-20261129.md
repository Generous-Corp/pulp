# Hardware graph virtual pilot receipt

The pilot was run from the committed implementation immediately before this
receipt. The installed consumer was configured against the Release install staged from
the checkout build at `/Volumes/Workshop/Code/agent-worktrees/pulp-hardware-graph-pilot/sdk`.
The staging directory was removed after validation.

```text
cmake -S examples/hardware-graph-virtual-pilot \
  -B build-hardware-graph-pilot -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DPulp_DIR=/Volumes/Workshop/Code/agent-worktrees/pulp-hardware-graph-pilot/sdk/lib/cmake/Pulp \
  -DCMAKE_PREFIX_PATH=/Volumes/Workshop/Code/agent-worktrees/pulp-hardware-graph-pilot/sdk
tools/ci/governed-build.sh cmake --build build-hardware-graph-pilot
ctest --test-dir build-hardware-graph-pilot --output-on-failure --no-tests=error
```

The consumer compiled with `-O3 -DNDEBUG` and CTest reported 2/2 passing.
The positive case proved exact MIDI channel 2, note 60, deterministic stereo
return, 32/32 and 17/47 callback partitions, publication to a two-channel
sample slot, and replay equality. The planted channel-1 route passed only after
the independent oracle observed silence and emitted
`HARDWARE PILOT planted defect detected: wrong-route`.

This receipt covers the virtual offline lane. It contains no physical MIDI or
audio send and provides no named-device, DAW, latency, or realtime deadline
qualification.
