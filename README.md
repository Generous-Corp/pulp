# Pulp

[![SDK](https://img.shields.io/github/v/release/Generous-Corp/pulp?label=SDK%20%2F%20CLI)](https://github.com/Generous-Corp/pulp/releases)
[![Claude plugin](https://img.shields.io/github/v/tag/Generous-Corp/pulp?filter=plugin-v*&label=Claude%20plugin)](https://github.com/Generous-Corp/pulp/tags)
[![Coverage](https://codecov.io/gh/Generous-Corp/pulp/branch/main/graph/badge.svg)](https://app.codecov.io/gh/Generous-Corp/pulp)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE.md)

Pulp is a C++20 framework for audio plugins and audio apps. You write your DSP
once as a `Processor`. Pulp builds it as VST3, Audio Unit, CLAP and a
standalone app, plus LV2, AUv3, AAX and browser targets where supported.

One `pulp` CLI creates, builds, tests, validates and signs a project. Coding
agents reach the same operations through an MCP server (a protocol that lets
AI tools call Pulp) and skills, so most testing runs offline, without a person
or a DAW.

On Apple Silicon Macs, plugin editors use [Vellum](https://github.com/Generous-Corp/vellum),
our GPU UI framework built on Skia and Dawn. Other platforms use Pulp's in-tree
UI layer. Neither embeds a browser.

Pulp is MIT licensed:

- use it in closed-source and commercial products;
- no royalties, and no obligation to publish your code;
- include Pulp's license notice with copies of Pulp.

Third-party SDKs keep their own terms. The VST3 SDK is fetched at build time,
and AAX and ASIO are SDKs you supply yourself.
[Licensing](docs/reference/licensing.md) lists every dependency.

## Quick start

```bash
curl -fsSL https://www.generouscorp.com/pulp/install.sh | sh
pulp create my-plugin && cd my-plugin && pulp run
```

On Windows, install with PowerShell instead:

```powershell
irm https://www.generouscorp.com/pulp/install.ps1 | iex
```

The macOS and Linux installer adds the matching SDK after the CLI. The Windows
installer installs the CLI only, so run `pulp sdk install` if `pulp sdk status`
lists no SDK.

`pulp create` scaffolds the project, builds the native formats for your
platform and runs the generated tests. `pulp run` opens the standalone app.

<details>
<summary><strong>Verify the installer before running it</strong></summary>

Download the installer and check it against the published SHA-256 sums.

**macOS / Linux**

```bash
(
  set -e
  curl -fLso install.sh https://www.generouscorp.com/pulp/install.sh
  curl -fLso SHA256SUMS https://raw.githubusercontent.com/Generous-Corp/pulp/main/tools/install/SHA256SUMS
  if command -v sha256sum >/dev/null; then
    sha256sum -c SHA256SUMS --ignore-missing
  else
    shasum -a 256 -c SHA256SUMS --ignore-missing
  fi
  sh install.sh
)
```

**Windows (PowerShell)**

```powershell
Invoke-WebRequest https://www.generouscorp.com/pulp/install.ps1 -OutFile install.ps1
Invoke-WebRequest https://raw.githubusercontent.com/Generous-Corp/pulp/main/tools/install/SHA256SUMS -OutFile SHA256SUMS
$expected = (Select-String -Path .\SHA256SUMS -Pattern ' install\.ps1$').Line.Split()[0]
$actual = (Get-FileHash .\install.ps1 -Algorithm SHA256).Hash.ToLowerInvariant()
if ($actual -ne $expected) { throw "Checksum mismatch for install.ps1" }
powershell -ExecutionPolicy Bypass -File .\install.ps1
```

A matching checksum means the script is the one Pulp publishes in source
control. Release assets can also be checked with the GitHub CLI:

```bash
version=1.288.3   # any release tag
asset=pulp-darwin-arm64.tar.gz
gh release download "v${version}" -R Generous-Corp/pulp -p "$asset"
gh release verify "v${version}" -R Generous-Corp/pulp
gh release verify-asset "v${version}" "$asset" -R Generous-Corp/pulp
```

Release tags are signed when they are created, and published releases are
immutable, so the commands above can check them.

</details>

## What a plugin looks like

A plugin is one `Processor` subclass. Each format adapter translates its host
API to these four methods.

```cpp
enum : pulp::state::ParamID { kGain = 1 };

class MyGain : public pulp::format::Processor {
public:
    pulp::format::PluginDescriptor descriptor() const override {
        return {.name = "MyGain", .manufacturer = "Example",
                .category = pulp::format::PluginCategory::Effect};
    }
    void define_parameters(pulp::state::StateStore& store) override {
        store.add_parameter({.id = kGain, .name = "Gain", .unit = "dB",
                             .range = {-60.0f, 12.0f, 0.0f}});
    }
    void prepare(const pulp::format::PrepareContext&) override {
        gain_ = state().param_reader(kGain);  // resolved once, off the audio thread
    }
    void process(pulp::audio::BufferView<float>& out,
                 const pulp::audio::BufferView<const float>& in,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        const float g = std::pow(10.0f, gain_.get() / 20.0f);  // one atomic load
        for (std::size_t ch = 0; ch < out.num_channels(); ++ch)
            for (std::size_t i = 0; i < out.num_samples(); ++i)
                out.channel(ch)[i] = in.channel(ch)[i] * g;
    }
private:
    pulp::state::ParamReader gain_;
};
```

One CMake call builds every format, with one-line entry points such as
`PULP_CLAP_PLUGIN(create_my_gain)` per format:

```cmake
pulp_add_plugin(MyGain
    FORMATS VST3 AU CLAP Standalone
    PLUGIN_NAME "MyGain"  BUNDLE_ID "com.example.mygain"
    MANUFACTURER "Example"  PLUGIN_CODE "MyGn"  MANUFACTURER_CODE "Exmp"
)
```

## Where it runs

macOS on Apple Silicon is the primary platform. The
[support matrix](docs/reference/capabilities.md) has the status of every
platform, format and feature.

| Platform | Status | Formats | Editor |
|---|---|---|---|
| macOS, Apple Silicon | usable | VST3, AU v2, CLAP, standalone usable; AUv3, AAX experimental | Vellum |
| macOS, Intel | experimental | as above | in-tree UI layer |
| Windows | experimental | VST3, CLAP, standalone partial; AAX experimental | in-tree UI layer |
| Linux | experimental | VST3, CLAP, standalone partial; LV2 experimental | in-tree UI layer |
| iOS | experimental | AUv3 | in-tree UI layer |
| Browser | experimental | WAM v2 partial, WebCLAP experimental | in-tree UI layer (Skia on WebGL2) |

Usable means it works for its purpose and may have rough edges. Partial means
some functionality has known gaps. Experimental means it works in tests and
its API or behavior may change. Parameters, state and the runtime are stable;
the Vellum integration, graphs, plugin hosting and the timeline engine are
experimental.

## What you get

- **Test without a DAW.** Processors render offline through a headless host,
  and editors are driven and captured headlessly. `pulp validate` runs
  whichever host validators are installed (auval, pluginval, clap-validator).
  [Testing](docs/guides/testing.md)
- **Measure audio.** Seeded test signals, THD and THD+N, frequency response,
  and least-squares tone fitting that checks aliasing below -100 dB, all as
  ordinary tests. [Measurement harnesses](docs/guides/measurement-harnesses.md)
- **Offline A/B.** `pulp audio render` runs a plugin bundle with no audio
  device. Render a reference and a candidate, then let the optional Audio
  Quality Lab show where they differ. [Audio Quality Lab](docs/guides/audio-quality-lab.md)
- **Perfetto tracing.** `pulp build --trace` makes a traced build that writes
  a `.pftrace` for ui.perfetto.dev. Default builds contain no tracing code, and
  `pulp ship` refuses a traced build unless you pass `--allow-tracing`.
  [Tracing](docs/guides/tracing.md)
- **Design import.** `pulp import-design` turns Figma, HTML, Claude Design,
  Stitch, v0, Pencil and React exports into native UI code, then compares the
  native render with the source. [Importing designs](docs/guides/importing-designs.md)
- **DSP hot reload.** Build a plugin's DSP as a reload library with
  `pulp_add_reload_logic()`. A rebuilt library swaps into the running plugin
  with a 12 ms crossfade when its reload ABI, build fingerprint and parameter
  contract match. [DSP hot reload](docs/guides/dsp-hot-reload.md)

## Documentation

The full documentation is at [generouscorp.com/pulp](https://www.generouscorp.com/pulp/).

- [Overview](docs/concepts/overview.md): what Pulp is and how the pieces fit
- [How it works](docs/concepts/architecture.md): threads, layers and the runtime
- [Design decisions](docs/concepts/decisions.md): what we chose and what it costs
- [Getting started](docs/guides/getting-started.md): create, build, run and test a plugin
- [CLI reference](docs/reference/cli.md) and [CMake reference](docs/reference/cmake.md)
- [API reference](https://www.generouscorp.com/pulp/api/index.html), generated with Doxygen
- [Coming from JUCE](docs/guides/coming-from-juce.md)

Example plugins will be published separately. Until then, start from the
templates `pulp create` generates.

## Agents

The CLI works with any coding agent. Skills in `.agents/skills/` load in both
Claude Code and Codex, and `AGENTS.md` points Codex at the same guidance.
Claude Code users can add the optional plugin for slash commands and the
`pulp-mcp` server:

```bash
claude plugin marketplace add Generous-Corp/pulp && claude plugin install pulp
```

Install the CLI first: the plugin uses the `pulp-mcp` binary the CLI installs.
Run `pulp doctor` to check the pairing. See
[Agent integrations](docs/agent-integrations.md) and the
[Claude Code plugin guide](docs/guides/claude-code-plugin.md).

<a id="build-from-source"></a>
## Build from source

```bash
git clone https://github.com/Generous-Corp/pulp.git
cd pulp
./setup.sh            # macOS / Linux bootstrap; Release, no examples
pulp build
```

On Windows, run `powershell -ExecutionPolicy Bypass -File .\setup.ps1` instead
of `./setup.sh`.

You need CMake 3.24+, a C++20 compiler (Clang 15+, GCC 13+ or MSVC 2022+) and
git-lfs. On Apple silicon Macs, `./setup.sh` and a configure with
`-DPULP_UI=vellum` fetch the Vellum SDK pinned in `pulp.lock` and check its
digest. `PULP_UI=none` skips it, and `pulp create --ui none` makes an
audio-only plugin with no editor. [Building](docs/guides/build.md) covers the
options, and [Choosing a UI](docs/getting-started/choosing-your-ui.md) covers
the editor choices.

A source checkout ships a project-local `.mcp.json`. After a build, start
Claude Code with `PULP_MCP_BINARY="$PWD/build/tools/mcp/pulp-mcp" claude` to
use the build-tree MCP server.

## Contributing

Contributions and plugin-author feedback are welcome. Report bugs and ask
questions in [GitHub issues](https://github.com/Generous-Corp/pulp/issues).
Every change goes through a pull request, required CI checks and the merge
queue. See [CONTRIBUTING.md](CONTRIBUTING.md).

Pulp's own CI and release tooling is separate. You do not need it to use or
contribute to Pulp.

## License

MIT. See [LICENSE.md](LICENSE.md). Third-party notices, including the projects
that informed Pulp's design, are in [NOTICE.md](NOTICE.md).
