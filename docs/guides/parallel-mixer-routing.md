# Parallel routing in a mixer graph

The levelizer places each node after its longest feed-forward dependency chain. In a
stereo mixer with 64 track gains, eight subgroup gains, and a master gain, the
track gains share a level and the group gains share the next level. A group
can gather its own eight tracks while another group gathers its tracks. Each
group's fan-in still accumulates its edges in order on one participant, which
preserves floating-point reduction order. The master waits for every group.
Input, master, and output are single-node levels in this fixture. Any level
with an audio output node also stays serial because output nodes can write the
same host bus.

An insert adds a dependency between stages on its track. Independent inserts
can run together when they share a level. Sends and sidechains add edges and can
move the receiving node to a later level. A cheap or narrow level can cost more
to dispatch than to run inline. A level barrier waits for the full level even
if a downstream node needs just one of its results.

The required parity test drives the serial and levelized executors on the same
built-in gain topology, with 32, 64, 128, 257, and 512 frames and one, two,
four, or eight participants including the caller. It compares both stereo
channels sample by sample as float bits and checks worker admission in the
multi-participant cases.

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
unresolved. Record the host, build mode, and exact main commit with the
measurements. Compare Apple Silicon DSP changes on the same host before
carrying conclusions across commits.
