# SignalGraph patch notation

The bounded SignalGraph profile of patch-language v1 builds the existing
`SignalGraph` through named typed mutations. It does not execute DSP itself.
This implements part of G2; graph-file live reload and the unsupported contracts
below remain required successors.

## Discover and author

Use `pulp graph catalog --json` to discover the default runtime constructors.
An application registers its existing `ProcessorRestoreDescriptor` or
`CustomNodeType` once in `pulp::host::GraphPatchCatalog`, then asks `to_json()`
for actual named ports and Processor parameter ranges. This projection calls
trusted factories on the control thread. Factories must return fresh instances;
finish registration before use and do not access a catalog concurrently.
The default CLI/MCP catalog contains audio input/output, gain and MIDI boundary
constructors. It also lists the four spectral constructors
(`pulp/spectral_analysis`, `pulp/spectral_stage`, `pulp/spectral_synthesis`,
`pulp/spectral_asset_morph`) with the owning `constructor` and the
`probe_identity` (FFT 256, hop 64, mono, 48 kHz) their ports were read from.
Audio port count follows the identity's channel count. The analysis, stage and
synthesis rows have `notation_state` `flow_2_arguments` and list their
`flow_2_arguments`; the audio boundary rows list `channels`. The asset morph row
stays `unsupported_typed_api_only`. Application Processor factories belong to
the application's C++ catalog; the tools do not load arbitrary plugin binaries
or code from notation.

The installed consumer uses the following ten-line patch. Its Processor's
existing descriptor declares MIDI capabilities and its StateStore declares
`level`; neither list is copied into a notation vocabulary.

```text
# flow 1
input : pulp/audio_in
midi : pulp/midi_in
voice : "com.example.PatchGain"
out : pulp/audio_out
midi.audio >> voice.midi
input.audio >> voice.audio
voice.audio >> out.audio
input.audio ~> voice.level @ 0.5
voice.level = 0.75
```

The same graph uses these public C++ authoring calls after the example's
Processor registration (14 lines):

```cpp
pulp::host::GraphPatchCatalog catalog;
register_patch_gain(catalog);
auto graph = catalog.make_graph();
auto input = graph->add_input_node(2, "input");
auto midi = graph->add_midi_input_node("midi");
auto voice = catalog.instantiate(*graph, "com.example.PatchGain", 1, "voice");
auto out = graph->add_output_node(2, "out");
graph->connect(graph->node(midi)->out("audio"), graph->node(voice)->in("midi"));
graph->connect(graph->node(input)->out("audio"), graph->node(voice)->in("audio"));
graph->connect(graph->node(voice)->out("audio"), graph->node(out)->in("audio"));
auto instance = graph->processor_node_instance(voice);
const auto& level = instance->parameter_catalog().front();
graph->connect_automation(input, 0, voice, level.id, level.range.min, std::lerp(level.range.min, level.range.max, 0.5f));
instance->state_store().set_value(level.id, 0.75f);
```

Check each typed mutation result in application error handling. The consumer
uses the parser's shared diagnostics for the same mutations.

The MIDI boundary's existing named port is `audio` with kind `midi`; the
name comes from the runtime's first-port naming, and the formatter writes it as
`midi.audio`. The port name `midi` is also accepted as an alias for a node's
single MIDI port, so `midi.midi >> voice.midi` parses to the same edge (and
`node->out("midi")` returns the same handle in C++). An exact port name always
wins; a node with no MIDI port, or with more than one, has no alias and the
name is refused as an unknown port.
Registered Processors expose `midi` alongside their existing audio channel
ports. Audio bus counts and port indexes retain their existing meaning.

Declarations use `name : Plugin/Module`; quote exact dotted type IDs and append
`@ integer` for a non-default type version. Node names are unique ASCII
identifiers. Ports and parameters accept single or JSON double quotes.
`>>` connects named ports, chains infer an intermediate output only when exactly
one exists, and the final hop may fan out with commas. Numeric parameter values
must be finite and exactly representable by their catalog range and step.
`#` starts a comment outside quotes when preceded by whitespace.

`source.port ~> destination.parameter @ depth` uses the existing sparse
control-rate automation API, with an unsmoothed Replace route. A source in
[0,1] maps to `[parameter.min, parameter.min + depth * span]`; depth is in [0,1].
This is a range mapping, not an additive modulation promise. Runtime clamping
and event consumption remain the existing Processor adapter's responsibility.

## Flow 2: constructor arguments

A document that starts with `# flow 2` accepts everything flow 1 accepts plus a
parenthesized argument list after a built-in type. Flow 1 parsing is unchanged:
a `# flow 1` document with an argument list is still a `SyntaxError` (invalid
type key), and flow 1 still refuses spectral keys with the owning constructor.

```text
# flow 2
analysis : pulp/spectral_analysis (fft 256, hop 63, channels 1, rate 48000)
in : pulp/audio_in (channels 1)
out : pulp/audio_out (channels 1)
pass : pulp/spectral_stage (fft 256, hop 63, channels 1, rate 48000, kind identity)
synthesis : pulp/spectral_synthesis (fft 256, hop 63, channels 1, rate 48000)
analysis.frames >> pass.frames_in
in.audio >> analysis.audio
pass.frames_out >> synthesis.frames
synthesis.audio >> out.audio
```

- `pulp/audio_in` and `pulp/audio_out` take `channels C`, 1 to 16. Without an
  argument list a boundary is stereo, as in flow 1. Channel `0` is the port
  `audio`; channel `k` is `ink` (input side) or `outk` (output side).

For a stem render, use one `pulp/audio_out` with 4, 6, ... 16 channels and
connect each track to a consecutive stereo pair. `pulp graph render patch.pat
--input tracks.wav --output mix.wav --stems` writes `mix.stem-1.wav`,
`mix.stem-2.wav`, and so on, plus `mix.wav`. The mix is the sample sum of the
stem pairs. `--stems` requires `--output`, refuses an odd or stereo-only output
boundary, and refuses destinations that already exist. The JSON result lists
the mix path in `output` and the ordered track paths in `stems`. `channels`
describes the stereo mix WAV, while `raw_channels` records the graph output
width. WAVs are staged privately before publication and existing destinations
are never replaced. If a late collision interrupts publication, earlier files
may remain; the text and JSON errors list successful links and the failed
destination without deleting a replacement written by another process. A
successful exit, not a mix file name, confirms a complete set. Publication
requires hard-link support on the destination filesystem, so a volume without
hard links refuses output.
- `pulp/spectral_analysis` and `pulp/spectral_synthesis` take
  `fft N, hop H, channels C, rate R`; `pulp/spectral_stage` also takes
  `kind identity`. N is a power of two from 256 to 16384, H is 1 to N / 2, C is
  1 to 16 and R is the sample rate in Hz. Every argument is required, in any
  order, each once. Frame edges use the named ports `frames`, `frames_in` and
  `frames_out`.
- The sample rate is explicit. Every spectral node in a document declares the
  same rate; a different rate is `SampleRateMismatch` on the line that
  disagrees. `prepare()` at any other rate fails with the spectral error
  `IdentityMismatch`, so a host cannot run the graph at a rate the text did not
  name.
- Canonical output writes arguments in the order above, writes the rate in the
  shortest spelling that reproduces its exact bits, and omits `(channels 2)`.
  The formatter writes `# flow 1` whenever a graph needs no flow 2 spelling, so
  existing documents keep their exact text.

Large payloads stay in JSON. A real-mask stage carries channels x bins gains
(at least 129); `kind mask` is refused and the formatter refuses a mask stage
with the gain count, never writing a stage that would drop its mask. Codec asset
nodes (`pulp/spectral_asset_morph`, asset sources) are refused the same way;
`GraphSerializer` embeds their assets with their hashes. Flow 2 codes:

| Code | Cause |
|------|-------|
| `SyntaxError` | Malformed or unknown argument, a missing argument, or a missing `rate` |
| `Duplicate` | An argument given twice |
| `ParameterOutOfRange` | FFT size, hop or rate outside its domain |
| `SampleRateMismatch` | Two spectral nodes declare different rates |
| `UnsupportedChannelLayout` | A channel count outside 1 to 16 |
| `UnsupportedContract` | A mask stage, an asset node, or a version other than 1 |

## Public API and tools

Include `<pulp/host/graph_patch.hpp>` and link installed `Pulp::host`.
`parse_graph_patch(text, catalog)` returns an isolated candidate graph or a
`GraphPatchDiagnostic`; `format_graph_patch(graph, catalog)` emits canonical
text. `load_graph_patch_json` and `load_graph_patch_file` provide strict saved
graph validation. Failed calls return no graph, leaving the caller's live graph
untouched. Factory side effects remain the application's responsibility.

```sh
pulp graph validate patch.pat --json
pulp graph fmt patch.pat
pulp graph save patch.pat --output patch.pulpgraph
pulp graph fmt patch.pulpgraph --notation
```

MCP `pulp_graph` supports `validate`, `fmt`, `catalog` and `diff` with the same CLI
implementation; `catalog` needs no path, and `diff` takes `before` and `after`. `fmt` is read-only. Diagnostics share
`valid`, `code`, `line`, `node`, `port`, `rule`, `suggested_fix` and `message`
across the public API and tools. Wrong port, wrong kind, instantaneous cycle,
duplicate, invalid number/range and unsupported state failures are explicit.
JSON document diagnostics have line zero; notation diagnostics identify the line.
CLI success also reports graph counts.

The strict saved-graph path restores nodes using `GraphSerializer` and
`ProcessorRestoreRegistry`, then validates and rebuilds every original edge.
It refuses dangling/index/kind/cycle/duplicate edges instead of accepting the
legacy loader's intentional dropped-edge behavior. `GraphSerializer` itself
remains tolerant for compatibility. Existing non-validation `.pulpgraph` CLI
operations retain that legacy loading behavior; notation inputs and notation
formatting use strict validation.

## Bounds and unsupported contracts

Notation accepts at most 1 MiB, 128 nodes, 512 edges and 16384 bytes per line.
Strict JSON uses the existing serializer file limit and the same node/edge
bounds. Canonical output sorts declarations by name and connection spellings;
numeric values use round-trippable float spellings. IDs are regenerated;
notation preserves authored topology and supported values, not editor layout,
prepared runtime history, publication policy or native DSP qualification.

Spectral analysis, identity stage and synthesis graphs are spelled in flow 2
(above). `GraphSerializer` saves only the bounded asset-replay subset (Audio
boundaries, the two-asset morph source, identity/mask stages and synthesis; see
[spectral asset replay](spectral-asset-replay.md)) and refuses every other
spectral graph, including one with an analysis node, so a flow 2 analysis graph
has no `.pulpgraph` form yet and `pulp graph save` refuses it.

The notation profile refuses hosted binary plugins, spectral mask stages and
asset nodes, sample regions, opaque Processor/custom state, audio boundaries
outside 1 to 16 channels, non-default node scalars outside Gain, feedback,
sidechain, dense modulation,
and sparse ranges that cannot be expressed exactly as a depth. Symbolic enum
values and duplicate port-name suffixes are not implemented in this profile;
use exact unique runtime names and numeric values. A type not constructible in
the supplied catalog is unsupported. Saved graphs with supported registered
Processor opaque state may validate through the existing registry restore contract,
but formatting refuses to discard it. Strict validation refuses custom-node state
whose restoration is deferred until `prepare()`, rather than certifying an
unapplied payload. Preserve richer state with `GraphSerializer` and its
owning typed APIs. This bounded profile is not full G2 completion.

## Installed consumer and evidence

`examples/graph-patch-consumer` is a standalone `find_package(Pulp COMPONENTS
host)` project. Its Processor plus registration and main are 100 lines
of glue. It restores the ten-line notation through `.pulpgraph`, then renders
257 frames independently checked against 0.375 for the first 64 frames (one
injected MIDI note) and 0.25 afterward. The numeric oracle follows directly
from input 0.5 times modulation level 0.5 plus the MIDI increment 0.125.

The focused C++ suite covers API named MIDI, stale/foreign handles, audio and
MIDI sharing a node pair, deterministic roundtrip, unsupported contracts,
negative diagnostics and several render block partitions. The installed CMake
fixture stages a fresh SDK, checks the public header digest, copies this
consumer outside the source tree and runs it. It also extracts the exact
14-line C++ block above, compiles it against the installed SDK and compares
its canonical graph with the ten-line notation. Its tool parity phase compares
all failure fields across C++/CLI/MCP and checks notation/save roundtrip.

## Required graph-file reload successor

`tools/cli/cli_common.cpp::snapshot_timestamps` feeds `watch_loop`, used by
`cmd_dev` and `cmd_loop` for rebuild/relaunch. Adding `.pat` or `.pulpgraph` to
that extension set alone cannot publish a graph to a running host. The successor
needs a host-owned live graph authority and an IPC lifecycle that routes a
strictly parsed candidate into the existing
`SignalGraph::PreparedTopologyEdit` prepare/commit boundary with generation,
failure and continuity receipts. Process replacement and prepared topology
publication are separate operations. No live graph-file reload is claimed here.

## Catalog-only authoring trial

An independent agent read only this guide and the emitted CLI catalog, with no
headers or C++ source. In about 40 seconds it authored and validated a separate
gain patch, then authored a reordered ten-line Processor/MIDI/modulation patch
and passed the installed consumer's numeric/roundtrip check. Initial attempts
omitted the required version directive; the diagnostic supplied the correction.
A renamed-node attempt exposed a consumer-harness assumption (lookup by the
name `midi`); the consumer now locates its MIDI boundary by runtime node type.
The trial used an existing Processor registration and did not independently
author registration glue. That ergonomic acceptance remains unmeasured.
