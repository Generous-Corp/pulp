# Overview

Pulp is a C++20 framework for audio plugins and audio apps. You write your DSP
once as a `Processor`, and Pulp builds it as VST3, Audio Unit, CLAP and a
standalone app, plus LV2, AUv3, AAX and browser targets where supported. It is
MIT licensed, so you can use it in closed-source and commercial products.

## Why Pulp exists

- To prototype plugins and apps quickly, and keep the same code when a
  prototype becomes a product.
- To let agents do real work. Build, test, render and inspect steps are CLI
  commands or MCP tools with machine-readable output.
- To reach several formats and platforms from one codebase.
- To build editors the way we like to work: C++ views or HTML-style
  JavaScript, reloaded while the plugin runs, designs imported from tools like
  Figma, all drawn on the GPU. An embedded browser adds a separate process and
  IPC between a plugin and its UI, which we prefer to keep out of audio tools
  such as sequencers.

## The pieces

```mermaid
flowchart LR
    subgraph dsp [DSP framework]
        P[Processor] --- S[StateStore<br/>parameters]
        P --- L[Signal library]
        G[SignalGraph<br/>runtime routing]
    end
    F[Format adapters<br/>VST3 AU CLAP LV2 AAX<br/>standalone WAM WebCLAP]
    E[Editor<br/>Vellum or in-tree UI]
    D[Design import] --> E
    P --> F
    E <-->|editor-host contract| F
    F <--> H[Host or DAW]
    T[pulp CLI, MCP server, skills,<br/>test harnesses, tracing] -.-> P
    T -.-> F
```

**DSP framework.** A plugin is one `Processor` subclass with four methods:
`descriptor()`, `define_parameters()`, `prepare()` and `process()`. Parameters
live in a `StateStore` as atomics that the audio thread reads without locks.
The signal library covers oscillators, filters, dynamics, delays, reverbs,
FFT, oversampling and analysis. For routing that changes at run time, such as
hosting other plugins or a user-editable rack, `SignalGraph` composes nodes
into a prepared, latency-compensated runtime. [Processing models](../reference/processing-models.md)
explains when to use which.

**Formats.** Each adapter maps one host API to the `Processor`: parameter
automation in both directions, MIDI, sidechains, state save and restore. One
`pulp_add_plugin()` call in CMake builds every format.

**Front end.** Formats open an editor through a toolkit-neutral contract, so
the DSP never links a UI. On Apple Silicon Macs the editor is built with
[Vellum](https://github.com/Generous-Corp/vellum), a separate UI framework on
Skia and Dawn. Elsewhere, Pulp's in-tree UI layer is used while it moves into
Vellum. Layout is CSS Flexbox and Grid. Editors can be C++ views or HTML-style
JavaScript that maps onto native widgets. [Choosing a UI](../getting-started/choosing-your-ui.md)

**Design import.** `pulp import-design` turns Figma, HTML, Claude Design,
Stitch, v0, Pencil and React exports into native UI code and compares the
native render with the source. [Importing designs](../guides/importing-designs.md)

**Agents and tooling.** The `pulp` CLI covers create, build, test, validate,
render, trace and ship. The MCP server and skills give coding agents the same
operations. Capability control is the documented mechanism for describing
which operations an agent may request on a live plugin, and `pulp authority`
helps locate the registry that owns each area. This overview describes those
interfaces; consult the linked implementation and tests for their current
behavior. [Agent integrations](../agent-integrations.md),
[Capability control over MCP](../guides/capability-control-mcp.md)
Code: `inspect/include/pulp/inspect/control_grants.hpp`, `tools/cli/cmd_authority.cpp`.
Tests: `test/test_control_grants.cpp`.

## Status

macOS on Apple Silicon is the primary platform. Parameters, state and the
runtime are stable. The `Processor` API, the DSP library and the macOS formats
are usable. Windows, Linux, iOS and the browser are experimental, as are the
Vellum integration, graphs, plugin hosting and the timeline engine. The
[capabilities reference](../reference/capabilities.md) lists the status of each
feature.

## Next

- [How it works](architecture.md): threads, layers and the hard problems
- [Design decisions](decisions.md)
- [Getting started](../guides/getting-started.md)
