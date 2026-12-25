# Getting Started

This page builds your first plugin. It installs the `pulp` CLI, creates an
effect, and runs it. The next two pages add a parameter with a knob and test
the plugin without a DAW.

## Install

macOS and Linux:

```bash
curl -fsSL https://www.generouscorp.com/pulp/install.sh | sh
```

Windows (PowerShell):

```powershell
irm https://www.generouscorp.com/pulp/install.ps1 | iex
```

The installer puts the CLI and the `pulp-mcp` server in `~/.pulp/bin/`
(`%USERPROFILE%\.pulp\bin\` on Windows). It adds that directory to `PATH` and
sets `PULP_MCP_BINARY` in your shell profile. On macOS and Linux, pipe into
`PULP_NO_MODIFY_PATH=1 sh` instead to have it print those two lines for you to
add yourself.

??? note "Verify the installer before running it"

    Download the script and check it against the published SHA-256 sums.

    macOS and Linux:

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

    Windows (PowerShell):

    ```powershell
    Invoke-WebRequest https://www.generouscorp.com/pulp/install.ps1 -OutFile install.ps1
    Invoke-WebRequest https://raw.githubusercontent.com/Generous-Corp/pulp/main/tools/install/SHA256SUMS -OutFile SHA256SUMS
    $expected = (Select-String -Path .\SHA256SUMS -Pattern ' install\.ps1$').Line.Split()[0]
    $actual = (Get-FileHash .\install.ps1 -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($actual -ne $expected) { throw "Checksum mismatch for install.ps1" }
    powershell -ExecutionPolicy Bypass -File .\install.ps1
    ```

    The installer checks the download against the checksums of its release. A
    release that is too old to have them installs only with
    `PULP_ALLOW_UNVERIFIED=1`.

    Release assets can also be checked with `gh release verify` and
    `gh release verify-asset`.

You need a C++20 compiler and CMake 3.24 or later. On macOS, install the Xcode
Command Line Tools (`xcode-select --install`). On Linux, install the ALSA,
X11 and fontconfig headers
(`sudo apt install libasound2-dev libx11-dev libfontconfig-dev`; other
distributions are in the [Linux guide](platforms/linux.md#dependencies)). Run `pulp doctor` to check the
toolchain; `pulp doctor --fix` repairs what it can.

## Create and run

```bash
pulp create my-plugin
cd my-plugin
pulp run
```

`pulp create` writes the project, configures it, builds the native formats for
your platform, and runs the generated tests. `pulp run` opens the standalone
app.

On macOS and Linux the installer also installs the matching Pulp SDK. The
Windows installer does not, so there the first `pulp create` downloads it. In
both cases the SDK comes from the GitHub release, is checked against the
release's SHA-256 sums, and is cached under `~/.pulp/sdk/<version>` for later
projects. `pulp sdk status` lists what is installed.

The new project looks like this:

```
my-plugin/
  CMakeLists.txt        pulp_add_plugin() and the test target
  pulp.toml             the SDK version this project builds against
  src/
    my_plugin.hpp       the processor class: descriptor, parameters, prepare
    my_plugin.cpp       process(), compiled once and shared by every format
    entry/              one small entry file per format
  tests/
    test_my_plugin.cpp  Catch2 tests that run the processor headlessly
```

The template is a dry/wet effect with one parameter, `Mix`, and an output level
meter. Its `process()` passes audio through where your effect goes:

```cpp
const float wet = dry; // TODO: replace with your effect processing
```

`pulp create --type instrument` makes a synth instead. `pulp create --help`
lists the templates and options.

## What gets built

By default a project builds the native formats for the host platform plus a
standalone app:

| Platform | Formats |
|---|---|
| macOS | VST3, AU, CLAP, standalone `.app` |
| Linux | VST3, CLAP, LV2, standalone |
| Windows | VST3, CLAP, standalone |

Browser targets (WAM, WebCLAP) and AAX are opt-in. AAX needs the Avid SDK,
which you supply; see [AAX](aax.md). `FORMATS` in `CMakeLists.txt` selects
what a project builds.

Rebuild after an edit with `pulp build`. `pulp dev` watches the sources and
rebuilds on change.

## The editor

A project with no UI option gets a generated editor with a control for every
parameter. With the Apple Silicon SDK that editor is drawn by
[Vellum](https://github.com/Generous-Corp/vellum); on other platforms it uses
Pulp's in-tree UI layer. On Apple Silicon, `--ui vellum` generates a Vellum view
you edit yourself, and `--ui none` builds an audio-only plugin with no editor.
[Choosing a UI](../getting-started/choosing-your-ui.md) compares them.

## Validate and install

```bash
pulp validate
```

`pulp validate` runs the format validators it finds: `auval` for Audio Units,
[pluginval](https://github.com/Tracktion/pluginval) for VST3, and
[clap-validator](https://github.com/free-audio/clap-validator) for CLAP.
Install the last two yourself if you want them.

Install a plugin only after it validates. A plugin that crashes during a DAW's
scan is worse than none. On macOS, `pulp build --install` runs the validators
and copies the AU, VST3 and CLAP bundles into `~/Library/Audio/Plug-Ins/` only
if they pass. Then restart your DAW so it rescans. When you are ready to share a build,
[Shipping](shipping.md) covers signing, notarization and installers.

## Keeping up to date

`pulp upgrade` updates the CLI. In a project, `pulp project pin` moves the SDK
version in `pulp.toml` and the matching `find_package(Pulp ...)` together. It
does not change your product's own version.

## Using an agent

To drive Pulp from Claude Code, install the CLI first, then the plugin:

```bash
claude plugin marketplace add Generous-Corp/pulp && claude plugin install pulp
pulp doctor   # checks that pulp-mcp is found
```

The plugin's MCP server is the `pulp-mcp` binary the CLI installed, so the CLI
must come first. `pulp upgrade --install` keeps it current. See
[Claude Code plugin](claude-code-plugin.md).

## Next

- [Add a parameter and a knob](first-parameter.md)
- [Test without a DAW](test-without-a-daw.md)
- [Building from source](build.md), to work on Pulp itself
- [CLI reference](../reference/cli.md) and [CMake reference](../reference/cmake.md)
