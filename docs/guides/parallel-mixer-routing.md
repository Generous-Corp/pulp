# Parallel routing in a mixer graph

Each level runs after its upstream dependencies. In the stereo mixer parity
test, 64 tracks share one level and eight subgroups share the next. Each
subgroup accumulates its tracks in edge order on one participant, preserving
floating-point reduction order. The master waits for every subgroup.

The parity test compares both channels bit for bit against the serial executor
at 32, 64, 128, 257 and 512 frames and across one, two, four and eight
participants. The count includes the render caller. One participant runs
every level inline. At higher counts, the test checks that the track and
subgroup levels dispatch and that every participant enters the worker pool.

Run the optional benchmark after building the test target. Replace `build`
with your build directory.

```sh
build/test/pulp-test-signal-graph-mixer-parallel '[mixer-bench]'
```

The benchmark times serial routing, inline levels, track dispatch, and both
track and subgroup dispatch. It reports time per block, speedup and paired
timing differences. The detection floor reflects timer resolution and variation
between batches. Workers stay awake during the benchmark. CTest discovers
only the parity case.
