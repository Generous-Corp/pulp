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

The current unverified design topics are:

- real-time safety and graph claim reporting;
- host and processor parameter provenance;
- latency alignment and reset behavior;
- DSP reload compatibility checks;
- signed baked-graph plans and host node lookup;
- oversampling measurements and detection floors; and
- transactional timeline edits and journal recovery.

These topics need implementation evidence and independent receipts before this
page can describe them as enforced behavior.
