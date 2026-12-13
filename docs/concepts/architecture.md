# How it works

This page covers the runtime model, the layers, and the problems that took the
most care to get right. [Design decisions](decisions.md) explains why each
choice was made and what it costs.

## Runtime and threads

```mermaid
flowchart LR
    Host[Host or DAW]
    subgraph adapter [Format adapter]
        direction TB
        subgraph audio [Audio thread]
            Proc["Processor::process()"]
        end
        subgraph main [Main and UI thread]
            Ed[Editor]
        end
    end
    Store[(StateStore)]
    Host -- "audio, MIDI, automation" --> Proc
    Proc -- "relaxed atomic reads" --> Store
    Ed -- "gesture begin, set, end" --> Store
    Store -- "edits with provenance" --> Host
    Proc -- "TripleBuffer: meters" --> Ed
    Ed -- "SpscQueue: commands" --> Proc
```

A plugin is one `pulp::format::Processor`. Each format adapter wraps it and
translates the host API:

- `descriptor()` returns metadata and the bus layout.
- `define_parameters()` registers parameters with the `StateStore`.
- `prepare()` runs before processing, off the audio thread.
- `process()` runs on the audio thread for every block.

| Thread | What runs | Rules |
|---|---|---|
| Audio | `process()`, parameter reads | No allocation, no locks, no exceptions, no I/O |
| Main and UI | Editor, event loop, change listeners | May allocate; locks held briefly |
| Host | `prepare()`, `release()`, state save and restore | Full access |

Threads communicate through primitives in `core/runtime`:

| Primitive | Use |
|---|---|
| `std::atomic` | One value, latest wins (parameters) |
| `SeqLock` | Several fields read together (transport) |
| `TripleBuffer` | Latest-value publication (meters, large swaps) |
| `SpscQueue` | Ordered events (MIDI, UI commands) |

Parameters are atomics in the `StateStore`. The audio thread reads them with
relaxed loads through a `ParamReader` resolved in `prepare()`, so a read is one
atomic load with no lookup. CLAP modulation is stored as a separate offset, so
it never overwrites the automated value.

## Layers

Subsystems live under `core/<name>/`, with public headers in
`include/pulp/<name>/` and implementation in `src/`. Lower layers never
depend on higher ones.

- `platform` and `runtime` sit at the bottom: OS detection, logging, the
  lock-free primitives above, SIMD, crypto.
- `state`, `audio`, `midi` and `events` build on them. `signal` is the DSP
  library and depends only on low-level value types.
- `format` holds the `Processor` interface and the adapters. Its core library
  links audio, MIDI, state and the graph runtime, and never links view code,
  so DSP builds and tests headless.
- `host` and `graph` provide plugin hosting and `SignalGraph`.
- `timeline`, `playback` and related modules make up the Creative Timeline
  Engine.

[Modules](../reference/modules.md) lists every subsystem with its status.

## The editor seam

Formats open an editor through a toolkit-neutral contract in
`core/format/include/pulp/format/editor_host.hpp`. An `EditorFactory` creates
the editor; a `ParamPort` gives it parameters with gestures; a `VisualPort`
gives it meter and analysis data read on its frame tick. Each plugin gets its
own factory from `pulp_add_plugin(... UI ...)` rather than a process-wide
registry, so several Pulp plugins in one DAW process do not collide.

Vellum editors connect through `integrations/pulp-vellum`, which presents a
`ParamPort` as a Vellum parameter model. A product with its own renderer can
use `integrations/pulp-native` instead. [Editor-host contract](../guides/editor-host-contract.md)

## Building

`pulp_add_plugin()` compiles the processor once into a `${target}_Core` object
library and links it into one target per format: `_VST3`, `_AU`, `_CLAP`,
`_Standalone`, and the others the platform supports. Each format needs a
one-line entry point such as `PULP_CLAP_PLUGIN(create_my_plugin)`.
[CMake reference](../reference/cmake.md)

## Hard problems

These are the parts of Pulp where the obvious design was wrong.
The entries below describe design intent and the test coverage that exercises
it. They are status notes, not a guarantee that every host, node, or runtime
path has been independently verified.
**Verification status: unverified.** The pointers below identify implementation
and test areas for follow-up; they are not end-to-end enforcement receipts.

**Design intent: exercise real-time safety in tests.** On macOS and Linux, the
real-time test suites replace the allocation and lock functions and abort when
one is called inside a no-allocation scope. This gives the test suite a way to
catch a regression before it reaches a session; it is test coverage, not a
blanket runtime guarantee. Graphs get a static report that labels each
real-time claim as proven by the framework, declared by a node, or unproven.
Code: `test/native_components/rt_intercept_test_support.cpp`,
`core/runtime/include/pulp/runtime/scoped_no_alloc.hpp`,
`core/host/include/pulp/host/graph_rt_report.hpp`.
Tests: `test/test_dsp_runtime_no_alloc.cpp`, `test/test_graph_rt_report.cpp`.

**Design intent: host parameter edits carry provenance.** The parameter-edit
path records where each write came from. The design goal is for an editor edit
to reach the host as a gesture without echoing host automation. Deciding this
by asking "is a gesture open?" failed when automation arrived while the user
held a knob. The value is read once so the host sees one consistent change.
Code: `core/format/include/pulp/format/host_parameter_edit.hpp`.
Tests: `test/test_host_parameter_edit.cpp`.

**Design intent: avoid mixed delays in latency compensation.** Parallel paths
are aligned to the largest declared latency. When a latency changes, the
aligner resets cleanly rather than intentionally playing two delays at once.
`process()` does not allocate in the documented path.
Code: `core/signal/include/pulp/signal/path_latency_aligner.hpp`,
`core/host/include/pulp/host/graph_timing_contract.hpp`.
Tests: `test/test_routing_primitives.cpp`.

**Design intent: check compatibility before DSP hot reload.** A rebuilt
processor library is intended to swap into a running plugin with a crossfade
of about 12 ms only after its reload ABI, build fingerprint and parameter
contract match the running one. The design keeps an incompatible rebuild off
the audio path.
Code: `core/format/include/pulp/format/reload/reloadable_shell_core.hpp`.
Tests: `test/test_reloadable_shell.cpp`, `test/test_param_contract.cpp`,
`test/test_build_fingerprint.cpp`.

**Design intent: baked graphs carry plans rather than code.** A `.pulpbake`
file holds the inputs to a graph plan, which `prepare()` recompiles
deterministically. Custom nodes are looked up in the host's registry by type
and version. The loader's documented path verifies the file's Ed25519
signature before parsing it.
Code: `core/host/include/pulp/host/baked_codec.hpp`,
`core/host/include/pulp/host/baked_graph_processor.hpp`.
Tests: `test/test_baked_codec.cpp`.

**Test coverage: measure oversampling.** The default polyphase IIR and
the linear-phase FIR have tests that report aliasing below -100 dB, using
least-squares tone fitting where a windowed FFT would hit its own leakage floor.
The low-latency `fir_biquad` kind is documented as rejecting about 7 dB.
Code: `core/signal/include/pulp/signal/oversampling.hpp`,
`test/test_oversampling_quality.cpp`, `test/test_oversampling_polyphase.cpp`.

**Design intent: use transaction and journal primitives for timeline edits.** Edits are commands
applied through transactions, saves go through a journal with crash-recovery
logic, and document schemas are versioned. The journal test exercises the
recovery path.
Code: `core/timeline/include/pulp/timeline/transaction.hpp`,
`core/timeline/include/pulp/timeline/file_journal.hpp`,
`core/timeline/include/pulp/timeline/schema_registry.hpp`.
Tests: `test/test_timeline_file_journal.cpp`.

**Test guidance: a passing test should be able to fail.** A check that cannot see a defect
passes silently. The project's test guidance asks for a negative control on
every absence claim and a stated detection floor for each audio measurement.
`tools/scripts/confirm_failure.sh` automates the control for a fix: it breaks
the fix, rebuilds, and reports whether the test failed.
Code: `tools/scripts/confirm_failure.sh`, `tools/scripts/test_confirm_failure.sh`.
