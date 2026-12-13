# Pulp

Pulp is a C++20 framework for audio plugins and audio apps. You write your DSP
once as a `Processor`. Pulp builds it as VST3, Audio Unit, CLAP and a
standalone app, plus LV2, AUv3, AAX and browser targets where supported.

One `pulp` CLI creates, builds, tests, validates and signs a project. Coding
agents reach the same operations through an MCP server and skills, so most
testing runs offline, without a person or a DAW.

On Apple Silicon Macs, plugin editors use
[Vellum](https://github.com/Generous-Corp/vellum), our GPU UI framework built on
Skia and Dawn. Other platforms use Pulp's in-tree UI layer. Neither embeds a
browser.

Pulp is MIT licensed. Use it in closed-source and commercial products, with no
royalties and no obligation to publish your code. Include Pulp's license notice
with copies of Pulp. Third-party SDKs keep their own terms; see
[Licensing](reference/licensing.md).

```bash
curl -fsSL https://www.generouscorp.com/pulp/install.sh | sh
pulp create my-plugin && cd my-plugin && pulp run
```

## Start here

- [Overview](concepts/overview.md): what Pulp is and how the pieces fit
- [Getting started](guides/getting-started.md): create, build, run and test a plugin
- [How it works](concepts/architecture.md): threads, layers and the hard problems
- [Design decisions](concepts/decisions.md): what we chose and what it costs
- [Choosing a UI](getting-started/choosing-your-ui.md): Vellum, audio-only, and the alternatives

## Where it runs

| Platform | Status | Formats | Editor |
|---|---|---|---|
| macOS, Apple Silicon | usable | VST3, AU v2, CLAP, standalone usable; AUv3, AAX experimental | Vellum |
| macOS, Intel | experimental | as above | in-tree UI layer |
| Windows | experimental | VST3, CLAP, standalone partial; AAX experimental | in-tree UI layer |
| Linux | experimental | VST3, CLAP, standalone partial; LV2 experimental | in-tree UI layer |
| iOS | experimental | AUv3 | in-tree UI layer |
| Browser | experimental | WAM v2 partial, WebCLAP experimental | in-tree UI layer (Skia on WebGL2) |

Stable means tested and unlikely to change in breaking ways. Usable means it
works for its purpose and may have rough edges. Partial means some
functionality has known gaps. Experimental means it works in tests and its API
or behavior may change. Parameters, state and the runtime are stable. The
[capabilities reference](reference/capabilities.md) lists every feature.

## What you get

The bullets below summarize documented intent and available commands.
**Verification status: unverified:** this page is not an end-to-end receipt for
the enforcement or runtime behavior described by the linked guides.

- **Test without a DAW.** Processors render offline through a headless host,
  and editors are driven and captured headlessly. `pulp validate` runs
  whichever host validators are installed (auval, pluginval, clap-validator).
  [Testing](guides/testing.md#plugin-validation)
- **Measure audio.** Seeded test signals, THD and THD+N, frequency response,
  and least-squares tone fitting that reports aliasing below -100 dB are
  available as ordinary tests. [Measurement harnesses](guides/measurement-harnesses.md)
- **Offline A/B.** `pulp audio render` runs a plugin bundle with no audio
  device. Render a reference and a candidate, then let the optional Audio
  Quality Lab show where they differ. [Audio Quality Lab](guides/audio-quality-lab.md)
- **Perfetto tracing (documented intent).** `pulp build --trace` is the documented way to request a
  traced build and a `.pftrace` for ui.perfetto.dev. The tracing guide records
  the intended default and the documented `pulp ship` guard with its
  `--allow-tracing` override; this page does not claim an end-to-end release
  guarantee.
  [Tracing](guides/tracing.md#never-ship-a-traced-build-and-how-the-guard-works)
- **Design import.** `pulp import-design` turns Figma, HTML, Claude Design,
  Stitch, v0, Pencil and React exports into native UI code, then compares the
  native render with the source. [Importing designs](guides/importing-designs.md)
- **DSP hot reload (documented intent).** Build a plugin's DSP as a reload library with
  `pulp_add_reload_logic()`. The hot-reload guide records the intended 12 ms
  crossfade design and its ABI, build-fingerprint and parameter-contract
  conditions; this page does not claim an end-to-end runtime guarantee.
  [DSP hot reload](guides/dsp-hot-reload.md#the-gates-fail-closed)

## Reference

- [CLI](reference/cli.md) and [CMake](reference/cmake.md)
- [Modules](reference/modules.md)
- [Processing models](reference/processing-models.md): `Processor` or `SignalGraph`
- [API reference](api-reference.md), generated with Doxygen
- [Skills](reference/skills.md): the agent skills Pulp ships
- [Licensing](reference/licensing.md)

Example plugins will be published separately. Until then, start from the
templates `pulp create` generates. Report bugs and ask questions in
[GitHub issues](https://github.com/Generous-Corp/pulp/issues).
