# Examples in the source tree

The `examples/` directory holds projects that Pulp's own build and tests use.
Each one proves a format adapter, a DSP lane or an SDK workflow end to end.
[`examples/README.md`](https://github.com/Generous-Corp/pulp/blob/main/examples/README.md)
lists every one with its purpose.

They are test fixtures, not starter projects. To start a plugin, use the
templates `pulp create` generates; see [Getting Started](getting-started.md).
Example plugins for users will be published separately.

## Timeline

`examples/timeline-phase1/` has three worked arrangements: decoded audio
playback, an editable step pattern, and multitrack graph routing with
automation, tempo and meter changes, and plugin delay compensation. The
[Timeline examples page](../examples/timeline-phase1.md) has the build,
headless-run and validation commands. `examples/timeline-session/` covers clip
launching and a full project; see [Timeline session](../examples/timeline-session.md).
SDK users should pair these with the [Timeline SDK guide](timeline-sdk.md) and
the standalone `examples/timeline-sdk-consumer/` project.

[`examples/timeline-plugin-proof/`](../examples/timeline-plugin-proof.md) is a
loadable plugin that owns a `DocumentSession`. It submits editor intents through
`SequencerUiHost`, persists canonical Timeline JSON as plugin state, embeds
`PianoRollView`, and rebinds every open view after edits, undo and state
restore.

## Sampler

`examples/PulpSampler/` is an eight-voice sampler with bounded file streaming,
loops, selectable interpolation, streamed mips and data-defined Sample Heritage
profiles. Read the [sampler playback chooser](sampler-playback.md) before
reusing its shared paged design for a simpler product. The
[PulpSampler page](../examples/pulp-sampler.md) documents the Heritage profile
format. Pulp ships no named profiles.

## Faust

These examples validate the checked-in part of the current Faust lane:
Pulp-owned reference DSP implementations, `FaustProcessor<T>` wrapping, and
headless regression tests. Pulp provides optional external codegen separately.
The adjacent `.dsp` files are authoring examples; Pulp does not claim that the
checked-in reference implementations were generated from or are
source-equivalent to them.

### FaustGain

**Path**: `examples/faust-gain/`
**Type**: Effect
**Purpose**: Smallest FAUST example. Validates metadata reflection, state
round-trip, and predictable gain processing.

### FaustFilter

**Path**: `examples/faust-filter/`
**Type**: Effect
**Purpose**: Multi-parameter FAUST effect. Validates parameter reflection and
expected filter behavior.

### FaustTremolo

**Path**: `examples/faust-tremolo/`
**Type**: Effect
**Purpose**: Modulation effect example. Validates another non-trivial reference
DSP shape through `FaustProcessor<T>`.

## Cmajor

This example validates the current Cmajor support lane in its truthful scope:
source-owned patch files plus an external-toolchain helper. It is **not** built
as part of the normal CMake example set and does not imply a bundled Cmajor
runtime.

### CmajorGain

**Path**: `examples/cmajor-gain/`
**Type**: Source-only effect example
**Purpose**: Minimal patch for validating Pulp's MIT-safe Cmajor workflow:
patch/source structure, helper diagnostics, and user-supplied `cmaj` codegen.

## JSFX

These examples validate Pulp's current bounded JSFX lane: source-only `.jsfx`
files plus explicit subset validation. They do **not** imply a bundled REAPER
runtime or full JSFX compatibility.

### PulpJsfxGain

**Path**: `examples/jsfx-gain/`
**Type**: Source-only effect example
**Purpose**: Minimal gain example validating `desc:`, slider declarations, and
the `@init` + `@slider` + `@sample` subset.

### PulpJsfxTremolo

**Path**: `examples/jsfx-tremolo/`
**Type**: Source-only effect example
**Purpose**: Modulation example validating the same subset with a more musical
processing shape.

### PulpJsfxDelay

**Path**: `examples/jsfx-delay/`
**Type**: Source-only effect example
**Purpose**: Memory-based delay idiom validating `@block` + `@sample` style in
the bounded subset.

## Building and testing

The example projects are off in a default configure. Turn them on with
`./setup.sh --examples` or `-DPULP_BUILD_EXAMPLES=ON`. Source-only Cmajor and
JSFX examples are checked by their own tools instead.

Each plugin example has a test file that runs its processor through the
headless host. Run one example's tests with `ctest --test-dir build -R <name>`.

Faust:

```bash
cmake --build build --target pulp-faust-gain-test pulp-faust-filter-test pulp-faust-tremolo-test -j8
ctest --test-dir build --output-on-failure -R Faust
```

Cmajor:

```bash
python3 tools/scripts/cmajor_external.py doctor \
  --patch examples/cmajor-gain/CmajorGain.cmajorpatch
python3 -m unittest tools/scripts/test_cmajor_external.py
```

JSFX:

```bash
python3 tools/scripts/jsfx_subset.py doctor --file examples/jsfx-gain/PulpJsfxGain.jsfx
python3 tools/scripts/jsfx_subset.py doctor --file examples/jsfx-tremolo/PulpJsfxTremolo.jsfx
python3 tools/scripts/jsfx_subset.py doctor --file examples/jsfx-delay/PulpJsfxDelay.jsfx
python3 -m unittest tools/scripts/test_jsfx_subset.py
```
