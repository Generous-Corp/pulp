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

The generated editor has a knob bound to the template's parameter and an
output level bar. The processor publishes an `output` meter channel only when
the bar's level changes by a step it can show (half a percent of its length), including
the fall to silence; the view reads it on the
host's idle tick and repaints only when the bar moves, so an idle editor draws
no frames. The generated test checks that publishing pattern. The bar shows the
last published meter snapshot, which updates when the loudest peak moves by a
visible step (blocks that leave it inside that step do not refresh the other
channel or the RMS). It reflects the last block the host processed: a host that stops processing mid-sound (a
suspended transport, a bypassed track) leaves it at that level until audio
runs again. The view follows three rules worth keeping in your own editors:
read meters on the idle tick rather than on a timer, repaint only when the
drawn value changes, and publish only when the published value would visibly change, so a steady or silent output publishes nothing.

The effect and instrument processor templates are shared by every `--ui`
choice, so every generated plug-in publishes the `output` meter and measures
its peak and RMS each block, whichever UI it uses. Only the Vellum editor
draws it.

## Vellum in a Pulp source build

Configuring the Pulp checkout itself (`pulp build` or plain CMake) resolves
Vellum on its own when the build asks for it: `-DPULP_UI=vellum`, or one of the
integration options (`PULP_ENABLE_PULP_VELLUM`, `_AUDIO`, `_COMPONENTS`,
`_SCENE`, `_RENDERER3D`, `_GRAPH`, or `PULP_UI_FROM_VELLUM_IN_TREE`). It looks
in this order:

1. An SDK you point at with `Vellum_DIR` or `CMAKE_PREFIX_PATH`. If its version
   differs from `pulp.lock`, configure prints one warning naming both; a
   different major version stops configure. Removing it from
   `CMAKE_PREFIX_PATH` goes back to the pinned release.
2. The selected release, already staged in `~/.local/share/pulp/vellum/<tag>`
   (by `setup.sh` or an earlier configure).
3. The selected release, downloaded into `~/.cache/pulp/vellum-sdk`, checked,
   and staged. `setup.sh` and configure take the same lock on the staging
   root, so concurrent runs stage it once.

`PULP_VELLUM` selects the release. Set it with `-DPULP_VELLUM=`, in the
environment, or as a top-level `vellum = "..."` key (before any `[table]`) in
the `pulp.toml` at the top of the source tree being configured; the first one set wins, in that order. This
resolution runs when Pulp's own CMakeLists.txt is configured: the checkout
itself, or a project that adds Pulp with `add_subdirectory`. A project built
against an installed Pulp SDK uses the Vellum SDK bundled with it, and does not
read these settings.

| `PULP_VELLUM` | Release |
|---------------|---------|
| `pinned` (default) | The one `pulp.lock` names, which this Pulp was tested with |
| `latest` | The newest published, non-prerelease release with an SDK for the target platform, looked up at most once a day per build directory (`-DPULP_VELLUM_REFRESH=ON` looks again on that configure) |
| `vX.Y.Z` | That release |

`latest` and an explicit tag print one warning when they select a release other
than the pinned one, since that pairing has not been tested. `latest` never
falls back to the pinned release: offline, configure stops and names the
releases already staged.

On Linux, the Vellum release that `pulp.lock` pins cannot take text input in a
plug-in editor: you cannot type into its text fields. Use Pulp's own UI, the
default on Linux, for an editor that needs them.

The lock lists platforms with a prebuilt Vellum SDK. A pinned archive must
match `vellum.sdk[platform].digest` in `pulp.lock`, and its staged copy's
manifest must match that entry's `manifest_digest`. Configure refuses a
staging that differs and names the directory to remove. For `latest` and
an explicit tag the checks are for integrity, not authorship: the release must
be immutable, and the archive must match both its own `SHA256SUMS` and the
digest GitHub records for it.

`PULP_UI=none` (on the command line or in the environment) turns every Vellum
option off, so nothing is found or downloaded and editor-less plug-ins build.
Setting `PULP_UI=vellum` again turns back on what it turned off.
In CMake it affects Vellum only; `PULP_UI=none ./setup.sh` also skips the Skia
and Dawn downloads.
Each target uses the SDK `pulp.lock` pins for its own platform, such as
`darwin-x64` for Intel macOS or `darwin-universal` for a universal build. When
the lock has no entry for the target, configure stops and names the platforms
that are pinned; point `Vellum_DIR` at your own SDK or use `PULP_UI=none`.
When the release cannot be downloaded, configure stops with one line naming the
release and the fix. `PULP_VELLUM_SDK_CACHE` and `PULP_VELLUM_SDK_ROOT` move the
archive cache and the staging root. Without them both are below your home
directory: `HOME`, or `USERPROFILE` in a Windows shell that has no `HOME`.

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
