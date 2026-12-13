# Design decisions

Each entry gives the decision, the reason, and what it costs. The code is the
authority; these notes explain it.
**Verification status: unverified.** These entries record design intent and
implementation pointers. They do not establish an end-to-end runtime or
enforcement guarantee.

## One Processor, adapters translate

**Decision.** A plugin is one `Processor`. VST3, AU, CLAP, LV2, AAX, standalone
and the browser formats are adapters around it.
**Why.** DSP is written and tested once, with no per-format forks.
**Cost.** Each adapter carries its format's quirks, and each format still needs
its own validation (auval, VST3 and CLAP load tests).

## Processor by default, SignalGraph for runtime routing

**Decision.** Fixed designs, including polyphony, sidechains, oversampling and
internal chains, are written as a `Processor`. `SignalGraph` is for routing
that changes at run time: hosting plugins, a user-editable rack, a graph loaded
from a file.
**Why.** A fixed topology is cheaper and easier to keep real-time safe.
**Cost.** Graph users pay for a prepared plan and a swap protocol.
[Processing models](../reference/processing-models.md)

## Parameters as atomics, modulation as an offset

**Decision.** Parameter values are atomics in the `StateStore`. CLAP modulation
is kept as a separate offset on top of the base value.
**Why.** The audio thread reads parameters without locks, and modulation never
overwrites automation.
**Cost.** The store does not ramp values per sample. Smoothing is the DSP's job.

## Host edits record provenance

**Decision.** Host and processor writes are marked where they happen. Any other
write on the editor thread is an editor edit, and only those are reported to
the host. VST3 and AU v2 use the shared helper. CLAP keeps its own event queue
and makes the same decision.
**Why.** Inferring the source from whether a gesture was open echoed host
automation back to the host.
**Cost.** More plumbing in each adapter.
Code: `core/format/include/pulp/format/host_parameter_edit.hpp`.
Tests: `test/test_host_parameter_edit.cpp`.

## Real-time safety tested on supported hosts

**Decision.** On macOS and Linux, the real-time test suites intercept
allocation and locks and abort inside a no-allocation scope. This is the
project's test mechanism for exercising the real-time paths; it is not a
runtime guarantee for every node.
**Why.** A regression can fail a test before it glitches a session, and release
builds pay nothing.
**Cost.** Release builds carry no guard, so coverage depends on tests reaching
each path.
Code: `test/native_components/rt_intercept_test_support.cpp`,
`core/runtime/include/pulp/runtime/scoped_no_alloc.hpp`.
Tests: `test/test_dsp_runtime_no_alloc.cpp`.

## Hot reload compatibility gates

**Decision.** The reload path checks the reload ABI, build fingerprint and
parameter contract before attempting to swap a rebuilt DSP library.
**Why.** The design is intended to keep a bad rebuild off the audio thread.
**Cost.** Changing parameters or latency needs a full reload.
Code: `core/format/include/pulp/format/reload/reloadable_shell_core.hpp`.
Tests: `test/test_reloadable_shell.cpp`, `test/test_param_contract.cpp`,
`test/test_build_fingerprint.cpp`.

## Baked graphs carry plans rather than code

**Decision.** A `.pulpbake` file is designed to store plan inputs and to be
verified before it is parsed. Custom node code comes from the host's registry.
**Why.** The intended loading path keeps foreign code out of a baked file.
**Cost.** The host must ship the same node pack and version.
Code: `core/host/include/pulp/host/baked_codec.hpp`,
`core/host/include/pulp/host/baked_graph_processor.hpp`.
Tests: `test/test_baked_codec.cpp`.

## Measurements state their detection floor

**Decision.** The project's test guidance asks each analyzer to state what it
cannot detect, keep gates above that floor, and prove the floor with a negative
control. `tools/scripts/confirm_failure.sh` can run the control for a fix.
**Why.** A gate that cannot see the defect is worse than no gate, because it
passes silently.
**Cost.** More test code, and advisory tools such as the Audio Quality Lab
cannot hold a required gate.

## A native GPU UI in a separate framework

**Decision.** Editors draw on the GPU through
[Vellum](https://github.com/Generous-Corp/vellum), a separate MIT framework
built on Skia and Dawn. There is no embedded browser. An optional WebView
remains for real browser content such as a code editor.
**Why.** A browser adds a separate process and IPC between the plugin and its
UI; a native renderer runs the JavaScript engine in-process. A separate
framework can be used without Pulp, and Pulp can support other front ends,
such as RmlUi or a product's own renderer.
**Cost.** Two UI layers exist until the move into Vellum finishes. The released
Vellum SDK covers Apple Silicon Macs today.

## Flexbox and Grid only

**Decision.** Layout is CSS Flexbox (through Yoga) and CSS Grid. Block flow,
tables, floats, multi-column and print pagination are out of scope.
**Why.** One layout pass fits the GPU render pipeline, matches what design
tools produce, and Flexbox matches React Native.
**Cost.** Pulp will never lay out arbitrary web pages.
[Layout model](../reference/layout-model.md)

## Smaller policies

- **Headless first.** The format core links audio, MIDI and state, never view
  code, so CI and agents can build and test without a UI.
- **CHOC first.** Common utilities (JSON, MIDI messages, FIFOs, text) come from
  [CHOC](https://github.com/Tracktion/choc) instead of being rewritten.
- **Dependency licenses.** Anything Pulp ships is MIT-compatible; no copyleft.
  Vendor SDKs such as AAX and ASIO stay optional and developer-supplied.
- **MIT.** Use Pulp in any product, closed or open, with no royalties.

Pulp's own CI and release tooling is separate, and you do not need it to use
Pulp. The projects that informed Pulp's design are credited in
[NOTICE.md](https://github.com/Generous-Corp/pulp/blob/main/NOTICE.md) and on
the [licensing page](../reference/licensing.md).
