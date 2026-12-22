# Plugin A/B benchmark

`pulp bench` provides an offline coordinator and a deterministic analysis contract
for comparing two plugin bundles. The command surface and analysis library are
experimental. The reusable worker supports CPU and fresh-startup measurements
for CLAP and VST3 bundles. AU workers remain unavailable until the host exposes
the exact loaded bundle identity. Memory, editor, idle and state suites remain
unavailable until their required time-series or lifecycle instrumentation is
implemented. Existing captures using the documented row contract can be
reanalysed with `report`.

```sh
pulp bench ab --a Reference.clap --b Candidate.clap --suite cpu --out comparison
pulp bench ab --resume comparison --json
pulp bench fairness --a Reference.clap --b Candidate.clap
pulp bench controls --a BenchFixture.clap --suite cpu
pulp bench report comparison --json
pulp bench env --json
```

The Rust front end forwards the original arguments to its matching `pulp-cpp`
companion before broker startup or update checks. Neither front end starts
background services on a bench invocation.

`pulp bench env` exits 0 when the default quiet gate passes, 1 when measured
conditions fail the gate, and 3 when a required observation is unavailable.
With `--json`, it returns the observations and failed checks for all three
outcomes. This command checks the host. It does not load a plug-in.

## Measurement and analysis

A plan fixes bundles, input hashes, worker binary, stimulus, state, content
manifest, suites, rates, block sizes, margin and seed. Defaults are 30 pairs,
44100/48000/96000 Hz, blocks 64/128/512, margin 0.05 and seed 1. Each configuration
uses AB, BA, AB, BA ordering. A worker runs one side in a fresh process through
the existing disposable-worker launcher. Workers must use `PluginSlot`; the
coordinator has no format-specific loader.

Quiet gates run before and after every run. Missing observations fail closed.
A rejected run is journaled and retried, at most three attempts by default.
Editor, visible idle and memory series require `--allow-onscreen`, visibility
throughout and continuous input-idle observation. The worker owns immediately
closing its window on user input. The deliberately occluded control exempts
only its B side from visibility, never from input-idle observation.

Each chunk handles one rate/block configuration, runs its controls first, and
then as many complete comparison pairs as its time budget permits. The default
cap is 120 minutes (`--chunk-minutes`, maximum 120). Ten seconds are reserved for
bounded gate acquisition/release overhead. Each worker has a timeout (default
60000 ms). An incomplete pair is never carried into a second lease.
`--resume` runs the next chunk with the saved plan; only `--json` may accompany
it. A chunk whose controls do not fit must be rerun with a suitable configuration
and worker duration, not silently shortened or accepted without controls.

`--gate-cmd` names an executable, not shell text. It receives `acquire <minutes>`
once per chunk and returns an opaque lease token on stdout; `release <token>`
is called once on exit. Both commands have five-second deadlines. The external
lease must expire independently if the coordinator is killed. Commands must
neither nest leases nor start a second chained lease. A failed acquisition
voids the invocation; a failed release is an execution error.

The default gate thresholds are in `tools/bench/default_gate.json` (installed
at `share/pulp/bench/default_gate.json`). An explicit `--gate-profile` uses the
same six fields. It sets maximum one-minute load, minimum input-idle seconds,
minimum available bytes, AC power, Low Power Mode off and nominal thermal state.
No host name is embedded.

Continuous metrics use B/A per pair (A/B for higher-is-better metrics), a
10,000-resample paired percentile bootstrap of the median, and a 95% interval.
A fixed MT19937-64 stream and rejection-sampled index mapping avoid standard
library distribution differences. A two-sided exact sign test against ratio 1
supplies the p-value; ties are omitted. Holm correction includes every planned
metric × configuration, including unavailable/descriptive entries with p=1.

- **Better:** upper interval below 1 − margin and Holm p < 0.05.
- **Worse:** lower interval above 1 + margin and Holm p < 0.05.
- **Same:** entire interval inside [1 − margin, 1 + margin].
- **Inconclusive:** otherwise, or fewer than 30 pairs.

Same is a result within the declared margin, not identity. One-sided zero
baselines have undefined ratios and read unavailable; observed zero/zero pairs
have ratio 1. Tail metrics are descriptive unless there are 30 pairs and at
least 10000 calls **in every contributing run on both sides**. Workers exclude
the first second of warm-up from per-block summaries.

Event samples are binary run indicators, never the total number of events in a
run. The two-sided exact McNemar test uses discordant pairs (paired binomial
probability), preserving the experiment's pairing. Zero/n versus zero/n passes
the A/A control. Nonsignificance alone does not assign an event equivalence
verdict. Planted-stall evidence also carries observed misses and planted stalls
per run, so a detector that only finds one of many stalls fails its control.

Controls compare A with itself, then apply wrapper-only plants on B. A/A must
fit inside the margin; a CPU plant of 2 × margin must read worse. Memory plants
must yield a delta interval inside 45–55 MB. Startup/editor delays must place
20 ms inside a strictly positive delta interval. The occluded editor must have
a nonzero cost delta and actually report occlusion. A blind control voids the
chunk and withholds the entire verdict table. Unavailable instruments retain
explicit unavailable results; they cannot grant calibrated metric verdicts.

## Capture and worker contract

`tools/bench/include/pulp/bench/bench.hpp` defines the coordinator hooks and typed
records. `worker.hpp` is the replacement seam for platform suites; its current
implementation is an explicit unavailable stub. The hidden CLI entry point is:

```text
pulp-cpp bench __worker --request <private-request.json> --result <private-result.json>
```

The coordinator uses a private temporary directory and reads the result file,
never plugin stdout. The request contains the full immutable plan and a
`request` object with configuration index, pair index, side, control and timeout.
All controls load A on both sides; `comparison` loads the named A or B.
The CPU plant is calibrated from A's measured block cost inside the wrapper.
Memory plants allocate and touch 50000000 bytes. The worker must implement
plants, timing, isolated loading, platform probes and equal-work evidence; no
caller-supplied `passed` field can bypass coordinator control evaluation.

Metric IDs, units, direction and event/tail semantics are defined by
`metric_catalog`. A successful worker includes a sample for every planned
metric. An unavailable sample has a null value and a reason. It must not omit
an instrument or substitute zero. The worker result includes environment,
fairness observations, output/state/content hashes, RMS, latency and aligned
null evidence. Reuse `tools/audio/analysis` for the latter; quality-lab judgment
is advisory. The B-side null residual must explicitly compare the corresponding
A output after alignment, regardless of AB/BA execution order. Until that
pairwise evidence is available, report it unknown and flag CPU results as
unequal work. A matching output hash establishes bit equality.

Fairness values use `bus_layout`, `channel_layout`, `plugin_type`, `sample_rate`,
`block_size`, `latency`, `tail`, `parameter_count`, `state`, `content`, `signing`
and `hardened_runtime`. The report compares every observed pair; an absent
value is unknown. Differences and unknowns appear above metric tables.

Memory series points contain `time_ms`, `footprint_bytes` and `editor_open`.
Platform workers must sample every 100 ms for at least 10 s open and 10 s after
close, and provide raw points for coordinator-derived peak, settled (last 2 s median), settle time (first time within
5% of settled), and released footprint. Replay requires both full observation
windows and inter-sample gaps between 50 and 150 ms; missing or malformed series
cannot supply memory verdicts or pass a planted-memory control. A scalar is not
a memory measurement.
Environment objects retain OS build, model, cores, power/thermal facts, CLI and
worker identities, bundle hashes/signing/team/hardened-runtime facts, stimulus
and content hashes, and sampled thread/QoS facts. An unavailable counter or
probe is explicit null with its reason, never zero.

## Persistence and reproduction

`--content-manifest` accepts `{ "files": [{ "path": "data.bin", "sha256":
"<lowercase SHA-256>" }] }`. Relative content paths resolve from that manifest's
directory. The coordinator verifies actual content bytes, not just the manifest
spelling, and checks input/worker identities before and after each worker.

`plan.json` is immutable. `rows.jsonl` is an append-only versioned journal with
`begin`, `run` and `end` records; every run includes both gates and its acceptance
status. Only a sealed, control-passing chunk contributes to analysis. A complete
but unsealed final line remains interruption evidence and can be resumed. A torn
JSON line is refused for manual evidence-preserving repair. A void batch cannot
be resumed. An exclusive `.writer-lock` directory prevents concurrent writers;
inspect an abandoned lock before removing it after a killed coordinator.

`report` consumes only the saved plan and raw rows, rechecks accepted gates and
run ordering, and recomputes both `report.json` and `report.md`. It never needs
the original bundles. The same analysis version and stored rows produce the
same bytes on the same floating-point platform. Cross-platform floating-point
byte identity is not promised. All report schemas live in `tools/bench/schemas/`;
the report schema is `pulp.bench.ab.v1`, with local definitions for the worker,
plan and journal contracts. Reports include expected/observed controls, per-run
evidence, fairness, per-metric n/medians/ratio/CI/Holm p/verdict/flags, events and
memory series summaries. A void report includes no verdict table.

Exit 0 means a report was produced, whatever its verdicts. Exit 1 means a void
batch, exit 2 means invalid input, missing worker or execution/protocol failure,
and exit 3 means a requested instrument is unavailable. A partial report says
incomplete and cannot assign a conclusive verdict.

## Tests and limits

Statistics, gates, deterministic ordering/replay, strict interchange and CLI
routing tests are registered in `test/cmake/bench_tests.cmake` without timing
labels, so they belong to the required macOS gate. Real plugin plants, paced
threads and visible editors require separate `performance`-labelled host
acceptance. The current synthetic controls prove coordinator logic only.

This measures one machine at one time. Results apply only to its gate, rates,
blocks, stimulus and state. Render-thread timers cannot see plugin-owned worker
threads; whole-process CPU covers those threads but not GPU work. Visible
editor measurements cannot run on headless or locked machines. DAW behavior
and subjective sound quality remain separate evidence.
