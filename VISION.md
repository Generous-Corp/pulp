# Vision

Pulp exists to make audio plugins and audio apps quick to prototype and
practical to ship, by a person or by a coding agent working with one.

## What we are building

- **A DSP framework.** One `Processor` per plugin, built as every format the
  platform supports. A DSP library, parameters and state, MIDI, plugin hosting,
  runtime-routed graphs and a timeline engine.
- **Tools that let agents do the work.** Every build, test, render and
  inspection step we rely on is a CLI command or MCP tool with machine-readable
  output, so changes can be checked offline without a DAW.
- **A native front end.** Editors written in C++ or HTML-style JavaScript,
  reloaded while they run, drawn on the GPU without an embedded browser. The UI
  framework, [Vellum](https://github.com/Generous-Corp/vellum), is a separate
  project so it can be used on its own and so Pulp can support more than one
  way to build a front end.
- **Honest measurement.** Audio and visual checks state what they cannot see,
  and the docs label each feature with its real status.

## Principles

1. MIT, with no copyleft dependencies in anything Pulp ships.
2. Use what you need. DSP builds and tests without any UI code.
3. One codebase across formats and platforms, with macOS on Apple Silicon as
   the primary platform today.
4. Layout is CSS Flexbox and Grid only. Block flow, tables, floats and
   multi-column are out of scope.
5. Real-time safety is tested, not assumed.

## What we will not do

Some things are out of scope by decision, such as video playback, in-app
purchase backends and VST2. See [Non-goals](docs/policies/non-goals.md). A
proposal to change direction should say which of the points above it changes.

## Further reading

- [Overview](docs/concepts/overview.md) and [How it works](docs/concepts/architecture.md)
- [Design decisions](docs/concepts/decisions.md)
- [NOTICE.md](NOTICE.md), including the projects that informed Pulp's design
</content>
</invoke>
