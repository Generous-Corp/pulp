# Parallel routing in a mixer graph

The levelizer places each node after its longest feed-forward dependency chain. In a
stereo mixer with 64 track gains, eight subgroup gains, and a master gain, the
track gains share a level and the group gains share the next level. A group
can gather its own eight tracks while another group gathers its tracks. Each
group's fan-in still accumulates its edges in order on one participant, which
preserves floating-point reduction order. The master waits for every group.
Input, master, and output are single-node levels in the gain-only fixture. Any level
with an audio output node also stays serial because output nodes can write the
same host bus.

An insert adds a dependency between stages on its track. Independent inserts
can run together when they share a level. Sends and sidechains add edges and can
move the receiving node to a later level. A cheap or narrow level can cost more
to dispatch than to run inline. A level barrier waits for the full level even
if a downstream node needs just one of its results.

The gain-only parity test compares the serial and levelized executors at 32,
64, 128, 257, and 512 frames and one, two, four, or eight participants. It checks
both stereo channels as float bits and requires a non-caller admission when
using multiple participants. A second case uses `SignalGraph::process()` with
a real 37-sample insert delay, a send return, and an insert that consumes a
sidechain. It checks that the send orders both receiving nodes and that delay
compensation aligns their output with the dry path across block boundaries.

## Configure a mixer graph

Call `set_parallel_routing_worker_count()` and
`set_parallel_routing_enabled(true)` before preparing an eligible
`SignalGraph`. Counts from 1 to 16 include the render caller. Use 1 for
inline levelized execution and 0 for the hardware-based default. The first
successful pool start fixes its size for the life of the graph. Read
`parallel_routing_worker_count()` from the control thread and inspect
`routed_execution_status()` to verify that the prepared path is selected.

Use the upstream signal as the source of a pre-fader send and the fader's
output as the source of a post-fader send. Connect each through its own send
gain to a return, then connect the return and dry path to the master. Attach
sidechains with `connect_sidechain()` on a plugin insert with sidechain inputs.
`pulp/host/mixer_routing.hpp` exposes effective send gain and strip audibility,
and `Panner::pan_gains()` evaluates the same pan law as the DSP panner. These
functions support authoring or inspecting graph controls. Forge exemption,
owner: hosting. The controls compose existing graph nodes and are outside the
Forge node catalog.

## Measure dispatch costs

This guide contains the measurement procedure. Speedup requires a recorded
benchmark run for the cited host, compiler, configuration, and commit.

Run the optional benchmark after building `pulp-test-signal-graph-mixer-parallel`:

```sh
ctest --test-dir build -L '^bench$' -R '^bench::Mixer routing' -V
```

The benchmark prints each level's static score in channel-samples. It changes
only the existing dispatch threshold between three levelized runs so the
tracks and buses can be enabled one at a time. Each level's reported delta is
its marginal dispatch cost in ns per block in the full graph. Negative deltas
mean the dispatch saved time. The input, master, and output have no dispatch
delta because the scheduler always runs them inline. End-to-end speedup
compares the compact serial route with the fully enabled levelized route.
Runs use continuous blocks with node-load timing disabled. The results
describe this gain-only graph and include any worker-pool inline fallback.

Each timing is the median of nine batches of 128 blocks. The detection floor
for a paired delta is the greater of two nominal clock ticks per batch
amortized over the blocks, or three times the median absolute deviation of the
paired deltas. The benchmark flags effects at or below that floor as
unresolved and requires `control_resolved=0` from two independently timed
runs of the same serial route. Record the host, build mode, and exact main commit with the
measurements. Compare Apple Silicon DSP changes on the same host before
carrying conclusions across commits.
