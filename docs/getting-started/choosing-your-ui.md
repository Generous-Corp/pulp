# Choosing a Pulp UI

These recipes select the UI dependency set during setup. The default is
Vellum; `none` keeps a project audio-only.

## Default Vellum plug-in

From a fresh checkout on Apple Silicon macOS, run:

```sh
./setup.sh
pulp create "My Effect"
pulp build
```

`setup.sh` reads the Vellum SDK asset URL and digest from `pulp.lock` and
stages the verified SDK, then prints the `CMAKE_PREFIX_PATH` a Vellum UI
project uses to find it. Other platforms continue with an audio-only setup
until a Vellum SDK asset is published for that platform.

`pulp create --ui vellum` generates a plug-in whose editor is a Vellum view
built through the pulp-vellum editor package (`pulp_add_vellum_editor_package`).
The `effect` and `instrument` templates support it, including their standalone
variants. Templates that use a script UI refuse it. Configure the project with
the staged SDK on `CMAKE_PREFIX_PATH`, or pass `Pulp_DIR` and `Vellum_DIR`:

```sh
pulp create "My Effect" --type effect --ui vellum
cmake -S "My Effect" -B build -DPulp_DIR=<pulp-sdk>/lib/cmake/Pulp \
      -DVellum_DIR=<vellum-sdk>/lib/cmake/Vellum
cmake --build build
```

Every format bundle carries the Vellum runtime libraries it needs.

## Vellum in a Pulp source build

Configuring the Pulp checkout itself (`pulp build` or plain CMake) resolves
Vellum on its own when the build asks for it: `-DPULP_UI=vellum`, or any
`PULP_ENABLE_PULP_VELLUM*` option. It looks in this order:

1. An SDK you point at with `Vellum_DIR` or `CMAKE_PREFIX_PATH`. If its version
   differs from `pulp.lock`, configure prints one warning naming both.
2. The selected release, already staged in `~/.local/share/pulp/vellum/<tag>`
   (by `setup.sh` or an earlier configure).
3. The selected release, downloaded into `~/.cache/pulp/vellum-sdk`, checked
   against the release's published `SHA256SUMS` (and, when pinned, against
   `pulp.lock`), and staged.

`PULP_VELLUM` selects the release. Set it with `-DPULP_VELLUM=`, in the
environment, or as a `vellum = "..."` line in the `pulp.toml` at the top of the
source tree being configured; the first one set wins, in that order. This
resolution runs when Pulp's own CMakeLists.txt is configured: the checkout
itself, or a project that adds Pulp with `add_subdirectory`. A project built
against an installed Pulp SDK uses the Vellum SDK bundled with it, and does not
read these settings.

| `PULP_VELLUM` | Release |
|---------------|---------|
| `pinned` (default) | The one `pulp.lock` names, which this Pulp was tested with |
| `latest` | The newest published, non-prerelease release, looked up at most once a day per build directory |
| `vX.Y.Z` | That release |

`latest` and an explicit tag print one warning when they select a release other
than the pinned one, since that pairing has not been tested. `latest` never
falls back to the pinned release: offline, configure stops instead.

`PULP_UI=none` (on the command line or in the environment) turns every Vellum
option off, so nothing is found or downloaded and editor-less plug-ins build.
In CMake it affects Vellum only; `PULP_UI=none ./setup.sh` also skips the Skia
and Dawn downloads.
The prebuilt SDK is darwin-arm64 only; on Linux, Windows, iOS and Intel or
universal macOS, `PULP_UI=vellum` builds without Vellum and says so in one
line, while a `PULP_ENABLE_PULP_VELLUM*` option needs your own `Vellum_DIR`.
When the release cannot be downloaded, configure stops with one line naming the
release and the fix. `PULP_VELLUM_SDK_CACHE` and `PULP_VELLUM_SDK_ROOT` move the
archive cache and the staging root.

## DSP only

To avoid the Vellum, Skia, Dawn and RmlUi dependency path:

```sh
PULP_UI=none ./setup.sh --deps-only
pulp create "My Effect" --ui none
pulp build
```

The `--ui none` project has no editor and contains only the DSP/plugin formats.

## RmlUi

There is no `pulp create --ui rmlui` editor package yet. RmlUi currently lives
in Vellum's standalone `rmlui/` module and Pulp's native adapter is
`integrations/rmlui-native`. Build the native surface and point CMake at an
installed Vellum SDK that includes `VellumRmlUi::Native`:

```sh
./setup.sh
cmake -S . -B build -DPULP_ENABLE_PULP_NATIVE=ON \
  -DPULP_ENABLE_RMLUI_ADAPTER=ON \
  -DCMAKE_PREFIX_PATH=/path/to/vellum/install
pulp build
```

This path is for products that already use RML/RCSS skins or Lua skin scripts;
RmlUi remains opt-in and is not fetched by the default Vellum setup.
