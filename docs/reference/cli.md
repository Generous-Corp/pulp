# CLI Reference

The `pulp` CLI wraps common build, test, validation, and shipping operations.

Source: `tools/cli/pulp_cli.cpp`

## Commands

### create

**Status**: usable

Create a new plugin project from templates. Checks environment, scaffolds source files, configures the project, builds the generated test plus the default platform outputs, and runs tests.

Default behavior is product-first:
- **SDK mode** (default for external projects): uses `find_package(Pulp)`, generates `pulp.toml`, and either reuses a checkout-built local SDK or downloads a cached SDK release when no local checkout hint is available
- **Source-tree mode** (`--in-tree` / `--example`): uses local source and adds the project to `examples/`

```bash
pulp create "My Gain"                              # effect plugin (default)
pulp create "My Synth" --type instrument           # instrument plugin
pulp create "MPE Synth" --type instrument --mpe    # instrument with MPE support
pulp create "My App" --type app                    # standalone audio application
pulp create "My Project" --type bare               # minimal skeleton
pulp create "My FX" --manufacturer "Acme Audio"    # custom manufacturer
pulp create "My FX" --output ~/projects/my-fx      # custom output directory
pulp create "Android App" --type app --targets android --no-build # scaffold Android files
pulp create "Debug Knob" --in-tree                 # add an example under examples/
pulp create "Kit Gain" --template ./my-template-kit # scaffold from a local template kit
pulp create "Agent Synth" --template agent-toolkit # synth an agent can drive through the broker
pulp create "Pinned FX" --pin                      # write an exact SDK version
pulp create "Debug FX" --debug                     # configure Debug instead of Release
pulp create "Audio FX" --ui none                   # audio-only, no UI/render stack
pulp create "Vellum FX" --ui vellum                # Vellum view editor
pulp create "My FX" --no-build                     # scaffold only, skip build
pulp create "My FX" --no-interactive               # CI/scripting mode (no prompts)
```

Standalone projects initialize a local SHA-256 Git repository with one initial commit by default. Use `--no-git` for a scaffold without Git, or `--object-format sha1` when interoperating with SHA-1 tooling. In-tree examples never initialize a repository. To publish a generated project, create the GitHub repository with `gh api user/repos -f name=<project> -f private=true -f hash_algorithm=sha256`, then add its remote and push `main`; GitHub must create the remote as SHA-256 because a SHA-1 repository rejects a SHA-256 push.

Available types: `effect` (default), `instrument`, `app`, `bare`. Built-in templates are in `tools/templates/<type>/`.

With `--manufacturer Acme`, a project named `My FX` gets the bundle ID `com.acme.my_fx`. Without `--manufacturer`, the manufacturer display name is `CHANGE-ME`, the bundle ID is `com.example.my_fx`, and the four-character manufacturer code comes from the project class name. Set `--manufacturer` before shipping.

`--template agent-toolkit` scaffolds a one-voice synth that registers the agent tool kit's vendor operations (presets, patch, offline render) and builds as a development-only Standalone that an agent reaches through the capability broker, the same way `examples/agent-toolkit-synth` does. It is always an instrument and builds only the Standalone, so `--type` is ignored. The CLI writes the same bundle ID to `CMakeLists.txt` and `src/agent_operations.cpp`. Keep those values identical if you customize the ID. See [Vendor operations](capability-control.md#vendor-operations).

`--template <name-or-kit-dir>` accepts either a built-in template name or an explicit local template kit directory containing `pulp.package.json`. Local template kits are validated before scaffolding, must declare kind `template`, and must export exactly one safe template directory. They do not execute package CMake, JavaScript, scripts, or dynamic libraries. If a template kit declares dependency packages, install those curated dependencies explicitly with `pulp add <id>` first; `pulp create` will not widen the trust boundary by adding them implicitly. A template kit only builds format targets for entry templates it exports, so a small CLAP/Standalone starter does not pretend to support VST3/AU.

Default output location resolution:
1. `--output <dir>`
2. `PULP_PROJECTS_DIR`
3. `~/.pulp/config.toml` with:

```toml
[create]
projects_dir = "~/Code/PulpProjects"
```

4. If run inside the Pulp repo: create the project next to the repo root
5. Otherwise: create the project in `./<name>`

Set `PULP_HOME` to move the default `~/.pulp/` home used for SDK/cache/config storage.

The full create path is meant to behave the same from a normal terminal, CI, or agent-driven workflows. The CLI prints which mode it selected and why, while `--no-interactive`, `PULP_PROJECTS_DIR`, and `PULP_HOME` make project creation predictable for automation. `--ui none` selects the audio-only `NO_EDITOR` path. `--ui vellum` emits a Vellum view in `src/` and links the pulp-vellum editor package; it requires an SDK that includes Vellum.

When the Rust front end runs its native `--ci` scaffolder instead of delegating to `pulp-cpp`, it creates files and prints the follow-up `pulp build` command, but it does not run doctor checks, SDK fetch/cache setup, project registration, configure, build, or ctest. Use the delegated C++ create path for the one-shot scaffold/build/test proof.

Mode truth:
- **SDK mode** means you are in an external project building against a pinned installed Pulp SDK artifact.
- **Source-tree mode** means you are inside the Pulp checkout building the repo or its examples against live source.
- `pulp create` defaults to SDK mode unless you explicitly ask for an in-tree example with `--in-tree`.

What the full create path does:
1. Runs `pulp doctor` checks (fails fast if environment is broken)
2. In standalone product mode: if run from inside a Pulp checkout, prepares pinned dependencies from that checkout and caches a local SDK install; otherwise downloads and caches the SDK release
3. Scaffolds source files from built-in templates or an explicitly named local template kit (processor, format entries, test, CMakeLists.txt)
4. In in-tree mode: adds the project to `examples/CMakeLists.txt`
5. In standalone product mode: generates `pulp.toml` with `sdk_version = "latest"` by default, an exact SDK version when `--pin` is passed, without machine-specific SDK paths. Built-in templates also get a README and a macOS workflow that installs the SDK version selected in `pulp.toml`, builds the project, and runs its tests
6. Configures (with `-G Ninja` when `ninja` is on `PATH` and the build dir is new, as `pulp build` does), builds the generated test target plus the default platform outputs, and runs tests
7. Leaves the project ready for `pulp build`, which you use for rebuilds, explicit targets, or optional deliverables after changing configuration

Built-in templates put processor and editor sources in `src/`, format entry points in `src/entry/`, and C++ tests in `tests/`. For a local SDK, point a fresh CMake configure at its package directory by setting `Pulp_DIR` in the environment or passing `-DPulp_DIR=...`.

The generated test target uses Catch2 3. When CMake can find an installed Catch2 at least as new as the pinned 3.16.1, within major version 3 (for example from `brew install catch2`, or a prefix on `CMAKE_PREFIX_PATH`), the project uses it and skips downloading and compiling Catch2; otherwise configure downloads the pinned Catch2 release archive and checks its SHA-256.

Notes:
- `pulp create` is meant to prove that a fresh machine and fresh project can scaffold, configure, build the default native outputs, and pass the generated tests.
- Use `pulp build` after `pulp create` when you want to rebuild, target a specific format/app target, or materialize optional deliverables after changing configuration.
- Browser targets such as WAM/WebCLAP are separate lanes and are not emitted by default by `pulp create`.

Default formats are platform-gated:
- **macOS**: VST3, AU, CLAP, Standalone
- **Linux**: VST3, CLAP, LV2, Standalone
- **Windows**: VST3, CLAP, Standalone
- **app/bare**: Standalone only

On macOS and Windows, AAX is optional. `pulp create` only scaffolds `aax_entry.cpp`
and includes the AAX target when an AAX SDK is already configured via
`PULP_AAX_SDK_DIR` or auto-discovered in a standard user-local SDK path. Linux
and Ubuntu do not support AAX.

### build

**Status**: usable

Configure and build the project. Auto-detects when CMake reconfiguration is needed. Works with both repo-based and standalone projects.

A standalone project's first configure (or one after the build dir's cache was moved aside) passes `-DCMAKE_PREFIX_PATH=<sdk>` for the SDK its `pulp.toml` selects: `sdk_path` when it holds that version, a local SDK built from `sdk_checkout`, or the cached download under `~/.pulp/sdk/<version>`; `sdk_version = "latest"` means the newest one installed. When none of those is on disk, `pulp build` hands the build to `pulp-cpp`, which downloads the pinned SDK or builds one from the checkout. Later configures keep the prefix the cache recorded.

```bash
pulp build                    # Build the targets affected by your diff (source checkout)
pulp build --all              # Build every target — do this before opening a PR
pulp build --target PulpGain_VST3  # Build specific target (always wins over the selector)
pulp build -j8                # Parallel jobs
pulp build --watch            # Build and watch for changes
pulp build --watch --test     # Build, watch, run tests on change
pulp build --watch --test-filter=Gain # Watch and run matching tests on change
pulp build --watch --validate # Build, watch, run quick validation on change
pulp build --install          # macOS: validate, then install built plugin bundles
pulp build --install --skip-validation # macOS debug escape hatch; bypasses validation
pulp build --allow-unsupported-sdk # Bypass the CLI-vs-project SDK guard (unsupported)
pulp build --check-identity    # Verify .pulp/identity.lock before configure (Track 3.12)
pulp build --check-identity --allow-identity-change  # Treat identity drift as a warning
pulp build --examples          # Source checkout: also configure/build the example projects
pulp build --dev-shared        # macOS: link plug-ins against the dev-only shared runtime (never shippable)
pulp build --seed-build        # New worktree: clone + retarget a sibling's warm build dir first (APFS)
pulp build --seed-build=../pulp-main  # Same, naming the donor worktree
pulp build --js-engine=v8      # Force the JS engine backend and reconfigure
pulp build --arch=universal    # Fat arm64+x86_64 build (runs on every Mac) — use for distribution
pulp build --arch=arm64        # Thin Apple Silicon only (or =x86_64 for Intel-only; default =host)
pulp build --trace             # Build with Perfetto tracing compiled in, into build-trace/
pulp build --format wam        # Build the WAMv2 (Emscripten) web plugin into build-wam/
pulp build --format wclap      # Build the WebCLAP (wasi-sdk) module into build-wclap/
pulp build -f wclap -j8        # Short form, with a cmake passthrough flag
```

Extra arguments are passed through to `cmake --build`.

`pulp build` makes shippable artifacts, so it links plug-in modules statically. When the build dir was left in dev-shared mode (`PULP_DEV_SHARED_UI=ON`, which `pulp dev` and `pulp loop` use for SDK projects on macOS), it reconfigures it back to static links and says so; that costs a relink, not a recompile. `--dev-shared` keeps or turns on dev-shared mode instead, and a non-empty `PULP_DEV_SHARED_UI` environment value (`1`/`ON` or `0`/`OFF`) overrides both. See [Fast plug-in relinks](../guides/build.md#fast-plug-in-relinks-pulp_dev_shared_ui).

In a Pulp source checkout `pulp build` is **focused by default**: it builds only the targets the working diff affects, selected by [`pulp affected`](#affected). The banner names the selection (`FOCUSED: building 3/1708 targets affected by your diff - run 'pulp build --all' before opening a PR`) and a full build is one flag away. `--all`, an explicit `--target`, or `PULP_BUILD_FOCUS=0` restore the full build; `--install` and `--validate` always build everything because every bundle must exist. The selector falls back to `all` (and says why) when the diff is empty, touches the build system, cannot be mapped, or exceeds ~40% of all targets. Standalone SDK projects are never focused. The first focused build in an existing build directory configures once to record the CMake file-API codemodel. The pre-push hook and Shipyard keep building `all`, so a focused green run is a development signal, not a landing gate.

In a source checkout each `pulp build` is also recorded in Shipyard's metrics store (`shipyard metrics watch --project pulp`) as `local-build/focused` or `local-build/all`, with its wall time, granted `-j`, where that grant came from, and the focused target count, through the same `tools/ci/record_build_metric.sh` recorder the governed build wrapper uses. It is silent when `shipyard` is not installed, adds a few tens of milliseconds, never changes the build's exit status, and `PULP_BUILD_METRICS=0` turns it off.

A fresh configure pins the generator and build type: `-G Ninja` when `ninja` is on `PATH` (except on Windows, where CMake chooses the generator), and `-DCMAKE_BUILD_TYPE=Release` unless `PULP_BUILD_TYPE` names another type (`PULP_BUILD_TYPE=Debug pulp build` for a debuggable tree). An existing build dir that is slower than those defaults is migrated: when its cache has a Makefiles generator (and `ninja` is available), an empty or `Debug` build type that `PULP_BUILD_TYPE` did not ask for, or examples ON without `--examples`, `pulp build`, `pulp dev`, and `pulp loop` move `CMakeCache.txt` and `CMakeFiles` into `build/.pulp-pre-migration/`, print one `Reconfiguring … (was: …)` line, and configure fresh. Xcode and Visual Studio build dirs are left alone, and `PULP_KEEP_BUILD_CONFIG=1` keeps any build dir as it is. In the Pulp source checkout a fresh configure also sets `-DPULP_BUILD_EXAMPLES=OFF`, because the example plug-ins and apps are roughly half of an incremental rebuild; pass `--examples` to turn them on. `pulp dev` and `pulp loop` accept the same `--examples` flag for their first configure, and `pulp design` turns examples on because the design tool lives under `examples/`.

**Warm-seeding a new worktree.** A fresh worktree normally pays a full configure plus every compile and link before its first useful build, even when a sibling worktree a few commits away already holds all of that. On macOS/APFS, `pulp build --seed-build` (or `PULP_SEED_BUILD=1`) runs `tools/scripts/seed_build_dir.py` before the first configure: it clones the donor's Ninja build dir in one `clonefile` call (shared blocks, no data copied), rewrites every text file that names the donor's source or build path, re-emits `.ninja_deps` and rehashes `.ninja_log` so unchanged edges stay clean, deletes any binary that embeds the donor path (a `-D` define carrying the source dir, a build-tree rpath), and gives unchanged clean sources the donor's mtimes. The first build then compiles and links only what differs from the donor; the receipt is `build/.pulp-seed-receipt.json` (`dirty_edges` is Ninja's own plan; `cmake_rerun_pending` names any CMake input that differs from the donor, in which case CMake re-runs first and the count is a lower bound). `--seed-build` picks the eligible sibling worktree (Ninja, built, same build type and `--examples` setting, same volume, not mid-build) closest to `HEAD`; `--seed-build=<worktree>` names one. Every unsupported case (another platform, cross-volume, no warm Ninja donor, build type mismatch, build dir already present) falls back to a plain configure and says so. The donor is only read.

`--format wam|wclap` (short: `-f`) builds a **web plugin format** instead of the native plugins, using a separate toolchain and build directory so it never collides with the native `build/`:

- `--format wam` configures with the Emscripten wrapper (`emcmake cmake`) into `build-wam/`. Requires `emcmake` on `PATH` — source your `emsdk_env.sh` first.
- `--format wclap` configures plain `cmake` with the wasi-sdk toolchain (`tools/cmake/wasi-toolchain.cmake`) into `build-wclap/`, producing a CLAP-in-WebAssembly `.wasm`. Errors clearly if the toolchain file is not in the checkout.

Web formats build to `.wasm`/`.js` and are not installed to native plug-in folders, so `--format` cannot be combined with `--install`, `--validate`, or `--watch`. See [web-plugin-support.md](web-plugin-support.md) for hosting the output.

`--trace` configures with `-DPULP_TRACING=ON` into `build-trace/`, so the binaries emit Perfetto traces that `pulp trace start` / `pulp trace stop` capture. It uses a **separate build tree** on purpose: `PULP_TRACING` reaches every translation unit, so toggling it inside one build directory would force a full rebuild in each direction. The cost is disk, not build time — the first traced build is a cold build, and after that the two trees rebuild independently.

For a standalone project the resolved SDK must itself carry Perfetto; an ordinary release SDK cannot be traced no matter what the project configures. Install one with `pulp sdk install --local --profile trace` (see [`pulp sdk install`](#sdk)). `pulp status` reports whether tracing is available in this project.

A traced build must not ship: it links Perfetto and carries a retained sentinel that `pulp ship` rejects. `--trace` therefore refuses `--install` unless you also pass `--allow-tracing`, and cannot be combined with `--format wam|wclap`.

Every developer-loop configure (`pulp build`, `pulp dev`, `pulp loop`, `pulp run`, and the project `pulp create` configures) passes `-DPULP_DEV_BUILD=ON` on a fresh build dir, or one whose cache never recorded the option, and keeps a recorded value. A dev build records the on-disk `UI_SCRIPT` path so the standalone host can hot-reload `ui.js`; the embedded editor is compiled in either way. `pulp ship sign|package|release` on such a project configure `build-ship/` from the dev cache (every configured entry except the dev-only switches, loaded through `cmake -C`; `PULP_DEV_BUILD=OFF`), build it, refuse if it lacks a plug-in artifact `build/` has, and ship from there; `check`, `notarize` and `share` read `build-ship/` once it exists. Pass `--allow-dev-build` to ship the dev build dir as it is.

`--check-identity` runs the same comparison as `pulp identity check` before the configure step, so a PR that changes an AU 4CC / VST3 FUID / CLAP id / AAX product code without re-recording the lock fails the build with a per-field diff. See `docs/reference/identity-lock.md`.

The `--watch` flag enters a file-watching loop after the initial build. It polls source files every 500ms and rebuilds on changes. Combine with `--test` to run tests after each successful rebuild and `--validate` to run quick dlopen checks.

On macOS, `--install` runs the strict validator gate before copying AU, VST3, and CLAP bundles into the user's plug-in folders. `--skip-validation` is only accepted together with `--install` and is intended for adapter debugging; `--install` cannot be combined with `--watch`.

For standalone projects (detected via `pulp.toml`), automatically sets `CMAKE_PREFIX_PATH` to the hinted local SDK when available, otherwise to the cached SDK release.
Before configure/build, `pulp build` also compares the active project's pinned `sdk_version` / `cli_min_version` against the running CLI. If the project is ahead, it fails fast and points at `pulp upgrade --install --to X.Y.Z` with the Rust launcher. Use `--allow-unsupported-sdk` only as an explicit unsupported escape hatch.

Inside a Pulp source checkout (`project(Pulp VERSION …)`), `pulp` always runs the CLI that matches the checkout. When the running CLI's version differs from the checkout's at all, the command is re-run through the checkout's `build/pulp`; when that does not exist yet, `build`, `dev`, `loop`, `run`, and `test` first build it (the checkout's own `setup.sh --deps-only` and a Release, examples-OFF configure for a fresh tree, then the `pulp-rust-cli` and `pulp-cli` targets through `tools/ci/governed-build.sh`) and re-run through it, refusing only when that build fails. Other commands run with a one-line note. In an SDK project (`pulp.toml`), those five commands refuse when the pinned `sdk_version` or `cli_min_version` is newer than the CLI. `--allow-unsupported-sdk` or `PULP_ALLOW_STALE_CLI=1` bypasses the guard once. The repository's SessionStart hook (`hooks/scripts/check-pulp-cli.sh --session-start`) also keeps an installer-managed `~/.pulp/bin/pulp` at the latest release: at most every 6 hours it resolves the latest tag and, when the CLI is behind, runs that release's `install.sh` pinned to it in the background, logging one line to `~/.pulp/state/cli-autoupdate.log` (opt out with `PULP_AUTO_UPDATE_CLI=0`).

When `pulp build` decides a CMake reconfigure is required, it also runs the FetchContent cache preflight from `pulp doctor --caches` first. If the shared cache (`~/Library/Caches/Pulp/fetchcontent-src/` on macOS, `$XDG_CACHE_HOME/pulp/fetchcontent-src/` on Linux, `%LOCALAPPDATA%/Pulp/fetchcontent-src/` on Windows) contains a dangling symlink or stale-commit entry, `pulp build` aborts with a one-screen remediation message instead of letting `cmake` blow up 200 lines into the configure log. Run `pulp doctor --caches --fix` to heal user-owned drift, or set `PULP_SKIP_CACHE_PREFLIGHT=1` to bypass the gate.

For a cold or dependency-pin-stale build of the Pulp source checkout (not a standalone project), `pulp build` runs the pinned dependency bootstrap before CMake. Ordinary CMake-only reconfigures do not rerun the bootstrap. The large, slow-changing dependency sources remain in the machine-wide FetchContent cache and the checkout receives lightweight links. Dependencies patched by Pulp are first materialized into a small build-local mutable copy, so concurrent worktrees never modify the shared source. The cache and checkout may live on different macOS volumes; set `PULP_SHARED_FETCHCONTENT_SOURCE_DIR` to put the shared cache on a specific mounted volume. Configure then requires VST3 and, on macOS, AudioUnitSDK to be detected; it fails instead of silently producing a reduced build and test matrix. Compiled objects and generated files remain isolated in each worktree's build directory. Set `PULP_SKIP_DEPENDENCY_BOOTSTRAP=1` only as an emergency bypass when a developer-managed checkout is already complete but the shared-cache bootstrap itself is unavailable; the fail-closed CMake dependency checks still apply.

When developing a dependency itself, use CMake's explicit `FETCHCONTENT_SOURCE_DIR_<UPPERCASE_NAME>` override to point that dependency at a writable checkout; an explicit source override takes precedence over the shared-cache default. Skia/Dawn development keeps using its specialized build options and cache selection. The automatic bootstrap optimizes the common pinned-dependency path without turning shared cached sources into the only supported workflow.

On Windows, `pulp create` and `pulp build` let CMake choose the generator for a new build directory. You can set `CMAKE_GENERATOR` before configuring to select a specific version of Visual Studio.

### test

**Status**: usable

Run the test suite via CTest. Builds first if no build directory exists. Works with both repo-based and standalone projects.

```bash
pulp test                     # Run the tests affected by your diff (source checkout)
pulp test --all               # Run every test — do this before opening a PR
pulp test -R Gain             # Run tests matching "Gain" (a filter always wins)
```

Extra arguments are passed through to `ctest`.

In a Pulp source checkout `pulp test` runs only the CTest tests whose programs the working diff affects (see [`pulp affected`](#affected)), passed to `ctest --tests-from-file` as literal names so Catch2 cases with duplicate display names are never regex-guessed. `--all`, any ctest selection flag (`-R`, `-E`, `-L`, `-I`, `--tests-from-file`), or `PULP_BUILD_FOCUS=0` runs the full suite. When nothing maps to the diff it says so and exits 0 without running ctest.

### affected

**Status**: usable

Print the CMake targets and CTest tests affected by the working diff. This is the selection `pulp build`, `pulp dev`, `pulp loop`, and `pulp test` use by default in a source checkout; exposing it lets agents and hooks build or test exactly that set.

```bash
pulp affected                 # Banner + target list + test count
pulp affected --json          # Machine-readable: mode, reason, targets, tests, totals
pulp affected --base main     # Branch base for the committed part of the diff
pulp affected --file core/view/src/widgets.cpp   # Ask about a specific file instead of git
pulp affected --threshold 0.6 # Fall back to all above this fraction of targets
```

The diff is the branch's merge-base with `--base` (default `$PULP_AFFECTED_BASE`, else `origin/main`) plus staged, unstaged, and untracked files. Mapping rules, in order: a build-system change (`CMakeLists.txt`, `*.cmake`) newer than the recorded codemodel means `all` (CMake regenerates the codemodel on every configure, so after one build has regenerated it the change maps normally); a compiled source maps to the targets listing it in the CMake file-API codemodel; a header maps to the targets whose objects include it, read from `ninja -t deps` or the Makefile `.o.d` files (without a database it widens to the owning directory's targets plus their direct dependents); each changed source or header with stem `S` also selects the test programs whose sources are `test_S.cpp` or `test_S_*.cpp`; a changed executable, bundle, or utility also selects the test programs that depend on it directly (`add_dependencies`); CTest tests are selected when their command runs an artifact of a selected target or names a changed file, and a selected test's `FIXTURES_REQUIRED` pulls in the fixture's setup tests and the targets that build them. An empty diff, an unmapped C/C++ file, a missing codemodel reply, or a selection above the threshold falls back to `all` with the reason in the banner.

The selector writes the CMake file-API query (`.cmake/api/v1/query/codemodel-v2`) into the build directory when it is missing; the next configure records the codemodel. Outputs land in `build/.pulp/affected/` (`selection.json`, `targets.txt`, `tests.txt`, `banner.txt`). The projection lives in `tools/scripts/changed_surface_inventory.py`, the changed-surface module Shipyard's exact-head plan already reads its CTest inventory and codemodel through: it reuses that module's ctest loader and gate corpus filter (the `validation|slow|performance|bench|quality-lab` label and `AudioWorkgroup` name exclusions), its codemodel reader, and the `families` declared under `[targets.mac.changed_surface_selection]` in `.shipyard/config.toml` (a family's `tests`, `extended_tests`, and `build_targets` are added when a changed path matches its `paths`). `tools/scripts/affected_targets.py` is the thin command behind `pulp affected`. Shipyard's plan remains fail-closed and merge-authoritative; the projection is best-effort by design, widening to `all` where the plan would refuse.

When `pulp test` triggers a cold-start build (no `build/CMakeCache.txt`), the FetchContent cache preflight from `pulp doctor --caches` runs first and aborts with a clear remediation message on any unhealthy entry — same gate `pulp build` applies, same `PULP_SKIP_CACHE_PREFLIGHT=1` bypass.

### status

**Status**: usable

Show project information for either SDK mode or source-tree mode.

```bash
pulp status
```

`pulp status` reports which mode you are in so external projects never silently depend on a random checkout and repo/examples never silently pick up a cached SDK.
In SDK mode it also reports the pinned SDK version plus the resolved SDK path and checkout hints when present.
In source-tree mode it also reports the effective PR workflow (`shipyard`,
`github`, or `manual`) and whether the selected workflow's local tool is
available. Public Pulp installs do not install Shipyard or GitHub CLI; those
are contributor/source-checkout tools checked when the PR workflow needs them.
Under the `shipyard` workflow it lists each Shipyard target that is opt-in in
`.shipyard/config.toml` (`default = false`), for example
`mac: opt-in, not run (GitHub required checks decide)`, so a PR with no local
Shipyard run is not mistaken for a broken lane.
It also reports the effective `pulp import-design` defaults, including whether
they came from the built-in `live/js` default, `~/.pulp/config.toml`, or
`PULP_IMPORT_DESIGN_DEFAULT_*` environment overrides.
The `Control broker:` line is observational. It attempts only a local carrier
connection: it does not create the runtime directory, remove a stale endpoint,
start a daemon, open a session, consume admission, register a client, or grant a
capability. With no trusted peer expectation, an accepting socket is reported
as `reachable-unverified`; it is never described as healthy or verified.
`pulp status --broker-only` prints only that line and exits 0, and needs no
project; it is the check the installer and `pulp upgrade` run after starting the
broker, so a `curl | sh` from any directory can pass it. A broker that does not
become reachable in time is a warning in both: the CLI is already installed.
On macOS and Windows it also reports whether an optional AAX SDK is detected. On
Linux and Ubuntu it reports AAX as unsupported.

### validate

**Status**: usable

Run plugin format validators on all built plugins.

```bash
pulp validate              # CLAP + VST3 (pluginval) + AU + optional AAX
pulp validate --all        # Also run vstvalidator and full AAX validation if installed
pulp validate --json       # Print JSON report to stdout
pulp validate --report out.json  # Write JSON report to file
pulp validate --strict     # CI gate: skipped-because-missing-tool ⇒ exit 1
pulp validate --screenshot # Capture plugin editor PNGs under artifacts/screenshots/
pulp validate --target standalone ./build/MyApp.app  # Validate an explicit macOS app bundle
```

**Validator-discovery preflight.** Before launching any validator,
`pulp validate` runs the same discovery that powers `pulp doctor --validators`.
If any validator on disk has a broken code signature (the classic case:
a copy of `pluginval` ripped out of its `.app` bundle, where amfid will
SIGKILL the process at launch with exit 137 and zero stderr), `pulp
validate` aborts with the exact path + remediation instead of letting
the run die mid-validation. Run `pulp doctor --validators --fix` to
clean up user-owned broken copies, or follow the printed sudo one-liner
for root-owned ones.

**Missing-validator policy.** If `clap-validator`, `pluginval`, `auval`,
or the AAX validator is not installed, affected plugins are reported as
`SKIPPED`. The default mode prints a loud warning listing which tools
are absent and how to install them — a green run without all four
validators is *not* the same as a run where all four passed. Use
`--strict` in CI (or any environment where partial coverage is a bug)
to treat those skips as hard failures.

Checks:
- **CLAP**: uses `clap-validator` if installed, otherwise falls back to CTest dlopen checks
- **VST3**: uses `pluginval` (strictness level 5, 30s timeout) if installed, otherwise skips
- **AU**: uses `auval` on macOS
- **AAX**: uses DigiShell + AAX Validator on macOS/Windows if installed via `PULP_AAX_VALIDATOR_DIR` or the recommended `~/SDKs/avid/aax-validator/` layout
- **VST3 (--all)**: also runs `vstvalidator` if installed (Steinberg SDK tool, optional)
- **AAX (--all)**: runs the broader `aaxval` test suite instead of the faster describe-validation probe

Flags:
- `--all` — run every available validator, including `vstvalidator` and full AAX validation
- `--json` — emit a machine-readable JSON report to stdout (conforms to `validation-report-v1.schema.json`)
- `--report <path>` — write the JSON report to a file
- `--strict` — treat skipped-because-missing-tool as a hard failure
- `--screenshot` — capture plugin editor PNGs under `artifacts/screenshots/` through `pulp::view::capture_view()`
- `--target <standalone|auv3|macho|all> <bundle...>` — run macOS runtime validators on explicit bundle paths instead of walking `build/{CLAP,VST3,AU,AAX}`

When a validator tool is not installed, the check is reported as SKIPPED with a clear message.
The JSON report conforms to `docs/contracts/validation-report-v1.schema.json`.
On Linux and Ubuntu, AAX validation is never attempted because AAX is unsupported there.

`--screenshot` is the project-facing batch capture path for built plugin
editors. It uses `capture_view()` so GPU-required views route through the GPU
capture backend, native-overlay-only views fail with an explicit reason instead
of producing a misleading blank PNG, and clear-only frames are rejected by the
screenshot content floor. This flag is best for validation artifacts; use
`pulp run --headless --screenshot <file>` when you need a one-shot standalone
capture.

In an SDK whose UI comes from Vellum, `--screenshot` is retired and counts as a
failed check. The editor is a Vellum view, so capture its UI with
`vellum screenshot --bundle B --output editor.png`. Capturing a built plug-in's
editor is tracked in
[vellum#894](https://github.com/Generous-Corp/vellum/issues/894).

Prints a summary with pass/fail/skip counts.

### run

**Status**: usable

Launch a standalone Pulp application from the build directory.

```bash
pulp run                                            # find and launch first standalone binary
pulp run PulpGain                                   # launch a specific target
pulp run MyApp -- --arg1                            # pass arguments to the launched binary
pulp run --headless --screenshot ui.png             # CI: render offscreen, save PNG
pulp run --headless --screenshot ui.png --frames 60 # render N frames before capture
pulp run --watch                                    # re-launch on source-file changes
pulp run --audio-inspector                          # open the live Audio Inspector window
pulp run --audio-probe-json probe.json              # dump live probe metrics as JSON, then exit
pulp run --audio-scope-json scope.json              # dump live scope acquisition/measurements JSON
```

Searches the active project's build output:
- standalone projects: `build/bin/`
- in-repo examples: `build/examples/`

`pulp run` launches a standalone host, so it may activate the system audio
output even when the UI is headless. The CLI prints a pre-launch notice by
default; set `PULP_RUN_AUDIO_NOTICE=0` only for deliberate quiet automation.
For no-speaker signal evidence, prefer the offline `HeadlessHost` / Audio
Doctor paths under `pulp audio validate`.

#### Headless / screenshot flags

- `--headless` — run without a window. The CLI forwards `--headless`
  to the launched binary and also sets `PULP_HEADLESS=1`, so binaries
  that read either source pick up the headless mode.
- `--screenshot <file>` — save a PNG to `<file>`. Implies `--headless`.
  Forwarded as `--screenshot <file>` and via `PULP_SCREENSHOT=<file>`.
  If `--headless` is given without an explicit screenshot path, the
  CLI defaults to `build/<target>.png`.
- `--frames <n>` — number of frames to render before capture. Default
  1. Forwarded as `--frames <n>` and via `PULP_FRAMES=<n>`.
- `--watch` — re-launch the binary whenever a source file changes.
  Composes with `--headless` / `--screenshot` so the dev loop can
  re-render PNGs on every save.

These flags are intended for CI auto-validation: any plugin standalone
that respects `PULP_HEADLESS` / `PULP_SCREENSHOT` / `PULP_FRAMES` (or
the matching argv flags) can be exercised end-to-end on every PR
without a real window or virtual display.

A screenshot-only run opens **no audio device** — no audio system, no
device, no render callback — so it can never make sound on a shared or
unattended machine. Meters and other live-signal UI therefore read zero
in the capture, and the Settings tab lists no devices. Two ways to keep
audio live: ask for a readout in the same run (`--audio-probe-json`,
`--audio-scope-json`, `--audio-capture-wav`, `--audio-capture-rolling`,
each produced by the render callback), or opt in explicitly with
`PULP_SCREENSHOT_KEEP_AUDIO=1` / `StandaloneConfig::screenshot_keeps_audio`
when the pixels themselves must show live signal.

A headless screenshot run also prints a few stable, info-level diagnostic
lines for support reads — never one per frame:

- `GpuSurface: adapter name="…" vendor="…" architecture="…" description="…"
  type=<integrated|discrete|cpu|unknown> backend=<Metal|D3D12|Vulkan|…>
  null=<true|false>` — the adapter Dawn picked, once per GPU surface.
- `GpuSurface: startup_ms instance=… adapter=… device=… surface=… graphite=…
  first_frame=…` — bring-up stage timings in milliseconds (macOS GPU window
  host; `n/a` marks a stage that was not measured).
- `Standalone: frame_ms frames=… p50=… p95=… max=… over16=… over33=…` —
  main-thread time per host frame up to the capture, with the counts over a
  16.7 ms and a 33.3 ms budget.
- `GpuDiagnostics: skia_bridge=<status> skia_records=… gpu_diagnostics_emitted=…
  truncated=… skia_text_suppressed=…` — whether the Skia log bridge is wired
  (`PULP_GPU_LOG_BRIDGE=1`) and what reached it. With the bridge installed,
  Skia's own records also appear as `skia: [<severity>] <message>`, capped at
  50 per process.

Each line is one physical line; field order is stable, and new fields are only
ever appended.

#### Capability control

The legacy `pulp run --inspect*` launcher flags are retired and rejected before
project discovery. Use `pulp control` with an exact instance identifier and a
typed registry operation for live capability work. Static profile discovery and
artifact auditing remain under `pulp control profiles` and `pulp inspect audit`.

#### Live Audio Inspector flags

The live Audio Inspector is a floating developer window that observes the
realtime output-boundary probe (peak/RMS/dBFS, clip/NaN counts, silence
runs). See the [Audio Inspector guide](../guides/audio-inspector.md) for
the full picture, including the in-app `Cmd/Ctrl+Shift+A` chord and the
dev-on/ship-off `PULP_ENABLE_AUDIO_PROBES` gating.

- `--audio-inspector` — open the live Audio Inspector window. Forwarded
  as `--audio-inspector` and via `PULP_AUDIO_INSPECTOR=1`. Does not imply
  `--headless` (a dev may want the visible window); composes with
  `--screenshot`, which then also captures the panel as
  `<stem>.audio-inspector.png`.
- `--audio-probe-json <file>` — the programmatic readout: after the
  frame delay, write the live probe's latest snapshot as a flat JSON
  object to `<file>`, then exit. Implies `--headless`. Forwarded as
  `--audio-probe-json <file>` and via `PULP_AUDIO_PROBE_JSON=<file>`.
  This is visually headless, but it still launches the standalone host and
  may open the live audio device. It is distinct from the offline
  `pulp audio validate` Doctor: the Inspector reads *live* metrics from a
  running host, the Doctor analyses a rendered WAV offline without speakers.
- `--audio-scope-json <file>` — the programmatic Scope readout: after the
  frame delay, write versioned `pulp.audio.scope.v1` JSON containing a copied
  sample-window acquisition plus measurements such as peak-to-peak, RMS, DC
  offset, crest factor, and conservative rising-zero frequency. Implies
  `--headless`, but still launches the standalone host and may open the live
  audio device. It cannot be combined with `--audio-inspector` because both are
  single consumers of the live capture FIFO.
- `--audio-scope-window <samples>` / `--audio-scope-trigger <none|raw|off|rising-zero>` /
  `--audio-scope-channel <index>` — acquisition controls for
  `--audio-scope-json`.
- `--audio-capture-wav <file>` — capture the live output to a WAV after the frame
  delay, then exit, so the offline `pulp audio validate` verbs can analyze it.
  `--audio-capture-frames <n>` sets the ring window (0 = as much as the ring
  holds). Implies `--headless` but still launches the live audio device, and
  shares the single capture FIFO with `--audio-inspector` / `--audio-scope-json`
  (the three are mutually exclusive). NOTE: this dumps the **earliest** window
  after the stream starts (int16), which is robust for `validate summarize` /
  `assert` (presence / level / clip / NaN); steady-state `doctor` (THD/response)
  and `compare` want `--audio-capture-rolling` instead.
- `--audio-capture-rolling <file>` — capture the live output to a **float** WAV
  after the frame delay, then exit. Unlike `--audio-capture-wav`, this keeps the
  **last** (steady-state) window — the window `validate doctor`/`compare` want —
  with no int16 quantization floor. `--audio-capture-rolling-frames <n>` sets the
  window (0 = as much as the ring holds). `--audio-capture-rolling-format
  float|int24` picks the sample format — **float** (default, full precision) or
  **int24** (integer, ≈ −144 dBFS floor, ~75% the size, universal DAW/tool
  compatibility). Implies `--headless` but still launches the live audio device.
  The standalone runs one capture mode per invocation, so this is mutually
  exclusive with `--audio-inspector`, `--audio-scope-json`, and
  `--audio-capture-wav`.

Display-only waveform controls:

- `PULP_AUDIO_INSPECTOR_TRIGGER=rising-zero` — opt into rising-zero-crossing
  trace alignment for a more stable visual display. Raw buffer display remains
  the default.
- `PULP_AUDIO_INSPECTOR_GRID=0` — hide the waveform grid.
- `PULP_AUDIO_INSPECTOR_SCALE=<n>` — zoom the horizontal window over the copied
  real samples (`1.0` shows the full captured buffer).

### cache

**Status**: usable

Manage the Pulp SDK and asset cache at `~/.pulp/` by default.

```bash
pulp cache                  # Show help
pulp cache status           # Show cached SDKs and assets with sizes
pulp cache fetch skia       # Download Skia GPU rendering binaries
pulp cache clean            # Remove all cached assets
```

**Subcommands**:

| Subcommand | What it does |
|------------|-------------|
| `status` | List cached SDK versions and downloaded assets |
| `fetch skia` | Download platform-specific Skia GPU binaries to `~/.pulp/cache/` by default |
| `clean` | Remove all files from the asset cache |

GPU rendering requires Skia binaries. If a standalone project enables GPU features, run `pulp cache fetch skia` to download them.
Set `PULP_HOME` to relocate the cache, SDK, and config root.

### doctor

**Status**: usable

Diagnose environment issues. Checks C++20 compiler, CMake version, git-lfs, LFS file state, stale git lock files, generated WidgetBridge API artifacts, external SDKs (VST3, AudioUnit), platform-specific dependencies, the expected project mode, and optional observational local control-broker reachability.

```bash
pulp doctor                          # show all checks
pulp doctor --fix                    # auto-fix issues where possible
pulp doctor --ci                     # non-interactive, exit codes only
pulp doctor --dry-run                # show what --fix would do
pulp doctor --versions               # CLI/SDK/Plugin version diagnostics
pulp doctor --versions --scan-parents # ALSO walk CWD ancestors for pulp_add_* projects
pulp doctor --versions --json        # emit the diagnostic as stable JSON
pulp doctor --validators             # discover auval / pluginval / clap-validator + verify signatures
pulp doctor --validators --fix       # ALSO remove user-owned broken copies; root-owned breakage prints sudo one-liner
pulp doctor --validators --dry-run   # preview what --fix would do
pulp doctor --caches                 # FetchContent shared-source cache health
pulp doctor --caches --fix           # heal user-owned dangling/stale-commit entries
pulp doctor --caches --fix --dry-run # preview heal without removing anything
pulp doctor --caches --json          # emit the cache report as stable JSON
pulp doctor gpu                      # bounded render + compute health evidence
pulp doctor gpu --json               # pulp.gpu-health-result.v2 JSON
pulp doctor gpu --no-render --json   # unverified inventory; acquires no GPU device
pulp doctor --host-quirks            # show the runtime DAW host-quirks policy + enforced accommodations
pulp doctor quirks                   # synonym for --host-quirks
pulp doctor --au-cache --dry-run     # preview macOS AudioComponentRegistrar refresh
pulp doctor --only WidgetBridge      # check generated WidgetBridge .d.ts/docs staleness
pulp doctor --only "Control broker"  # run only the non-mutating local carrier probe
pulp doctor --only "git locks"       # run only the stale git lock-file scan
```

#### `git locks`

Git guards index and ref writes with a `*.lock` file. When the process holding
one dies without cleaning up, the lock survives and every index- or ref-writing
git command in that checkout fails, while reads (`git status`, `git diff`) keep
working — so the checkout looks healthy and only writes are dead, which is why
one can persist for days unnoticed.

The row reports a lock only when all three hold: it exists, **no live process
holds it**, and it is older than one hour. A lock a running `git commit` holds
is the normal state and is never reported, and neither is one whose holder
cannot be determined (no `lsof` on the host, or Windows, where the check stays
silent). Override the age with `PULP_DOCTOR_STALE_LOCK_MINUTES`.

The scan covers this checkout's git dir, the shared common dir — so a lock in
the primary checkout is visible from every linked worktree — and each sibling
worktree's index and HEAD locks.

Remediation is deliberately manual: `--fix` will not remove a lock, because
deleting one a live process is about to use is worse than the stale lock
itself. Confirm nothing is running against that checkout, then delete the
listed file.

The optional `Control broker` row never contributes to a failing doctor exit.
It uses the same connection-only probe as `pulp status`, performs no daemon or
authority mutation, and reports an accepting socket without a trusted peer

expectation as `reachable-unverified`, not healthy or verified.

#### `gpu`

`pulp doctor gpu [--no-render] [--json]` performs bounded work through Pulp's
existing Dawn/WebGPU rendering and compute paths. The render probe creates an
offscreen surface, submits a known draw, reads pixels back, and verifies the
result. The compute probe submits a known workload, maps the result, and checks
the returned values. `--no-render` is an inventory/preflight mode that acquires
no GPU device, performs no active probes, and returns `unverified` rather than
treating omitted work as a pass.

The JSON result follows the installed
[`pulp.gpu-health-result.v2`](../contracts/gpu-health-result-v2.schema.json)
contract. Each stage distinguishes `pass`, `fail`, `unavailable`, and
`unverified`, and includes the measured facts and remediation needed to
interpret it. New active runs record `measured_at_utc` immediately before probe
execution; older stored v1 results without that optional field still parse but
cannot support a freshness-checked run attestation. Adapter identity is
reported only from adapter metadata returned by Dawn. A Metal, D3D12, Vulkan,
or other backend name does not prove that an adapter is discrete hardware, and
the null/software backend is never reported as a hardware pass. Identities are per probe: independently acquired
Renderer3D, HeadlessSurface, and GpuCompute devices are not asserted to be the
same device. An aggregate pass requires authentic identity from at least one
required probe plus real render/readback/content proof from the required probe
set; inspect each probe when device correlation matters.

Exit status is part of the result contract:

| Exit | Meaning |
|---:|---|
| `0` | All required probes passed real-work checks, including render/readback/content, and at least one required probe reported authentic adapter identity. |
| `1` | The requested work completed and a measured assertion failed. |
| `2` | A requested stage was unavailable or its evidence could not be verified. |

In an SDK whose UI comes from Vellum (`PULP_UI_FROM_VELLUM_IN_TREE`), Pulp's
own check is the compute probe. The Renderer3D and Skia/Graphite probes are
recorded as unavailable, so the JSON result's own verdict is `unavailable`
(Pulp proves no rendering there) unless the compute probe measured a failure,
which outranks them and makes the verdict `fail`; rendering health is handed to
`vellum diagnose-gpu`, found the way [`pulp ui`](#ui) finds the Vellum CLI.
Under `--json` Vellum's output goes to standard error, so standard output stays
one document. The exit status combines the compute probe's verdict with
Vellum's: `0` only when the compute probe passes and `vellum diagnose-gpu`
passes, `1` when either fails, and `2` otherwise. A compute failure therefore
still produces exit `1` even when Vellum reports its rendering probe
unavailable. `vellum diagnose-gpu` runs the SDK's own `vellum-gpu-adapter-probe`
(shipped in `bin/` by Vellum SDKs that provide it), which renders a fixed scene and checks
the adapter identity and three sampled pixels. Vellum exits `4` when the
rendering capability is unavailable (no usable device, or an older Vellum with
no probe); doctor gpu then says the check is unavailable, leaves the reason to
Vellum's own report, and a passing or unverified compute probe exits `2`.
`--no-render` runs neither.

In this mode the printed verdict and the exit status are separate answers, so
don't treat them as equal. The verdict covers only evidence Pulp measured; the
exit status also carries the floor `vellum diagnose-gpu` reported; and Vellum's
own report is surfaced separately, never folded into the verdict.

The installed `pulp` command delegates to its installed sibling `pulp-cpp`, so
the diagnostic works from any current directory and does not depend on a source
checkout. The `pulp_gpu_doctor` MCP tool exposes the same typed result and the
command's exit status through the installed sibling binaries; an MCP client
receives the evidence even when the status is 1 or 2. In the Vellum mode, where
the exit status can differ from the JSON verdict, the tool does not hold the
exit to the verdict: it requires the `gpu-compute-magnitude` probe, accepts an
exit no better than that probe's verdict allows (a failing compute probe exits
`1`; only a passing one may exit `0`), and returns Vellum's diagnose-gpu report
separately as `structuredContent.rendering`. The in-tree Vellum-mode test
drives the installed `pulp-mcp` beside `pulp-cpp` for each `vellum
diagnose-gpu` answer.

`pulp doctor --host-quirks` reports whether Pulp is enforcing DAW
host-quirk accommodations and under which policy. It prints the effective
tier policy (`off` / `validated-only` / `all`) and where it came from
(compile-time default, the `PULP_HOST_QUIRKS` env var, or a programmatic
`set_host_quirk_policy()` call), the detected host + version, and the list
of currently-enforced accommodations with their validation tier. The same
section is appended to the default `pulp doctor` output.

Override the policy at runtime without recompiling:

```bash
PULP_HOST_QUIRKS=off            pulp doctor --host-quirks  # disable all accommodations
PULP_HOST_QUIRKS=validated-only pulp doctor --host-quirks  # only bench-validated fixes
PULP_HOST_QUIRKS=all            pulp doctor --host-quirks  # every detected quirk (default)
```

Per-quirk provenance — `source_type`, `evidence`, and `last_verified`
dates — lives in `core/format/host-quirks.json`. See
[host-quirks policy](host-quirks-policy.md) for the full opt-in / opt-out
story and the precedence rules.

`pulp doctor --au-cache` refreshes macOS Audio Unit registration metadata by
stopping `AudioComponentRegistrar` so macOS respawns it on the next AU host scan.

In source-tree mode, the default doctor includes `WidgetBridge generated API`.
It verifies that `packages/pulp-react/src/bridge-globals.generated.d.ts`,
`packages/pulp-react/src/bridge-mock-functions.generated.ts`,
`packages/pulp-react/src/bridge-mock-safe-functions.generated.ts`, and
`docs/reference/js-bridge.md` exist and carry the current embedded input
fingerprint for the bridge manifest, generator, and capability inputs. Run
`python3 tools/scripts/generate_widget_bridge_api.py --check` for the exact
content check, or run `python3 tools/scripts/generate_widget_bridge_api.py --write`
manually to refresh stale outputs.
Use it after changing AU `Info.plist` metadata such as type, manufacturer, or
description when `auval` or a DAW still sees stale values. `--dry-run` prints
the command instead of running it. On non-macOS hosts the flag is accepted as a
no-op and exits 0 so cross-platform scripts do not need OS conditionals.

Checks are platform-gated — only relevant checks run on each OS:
- **macOS**: git, compiler, CMake, git-lfs, LFS files, VST3 SDK, AudioUnitSDK, optional AAX SDK/validator, build state
- **Linux**: git, compiler, CMake, git-lfs, LFS files, VST3 SDK, ALSA dev headers, X11 and fontconfig dev headers, build state
- **Windows**: git, compiler, CMake, git-lfs, LFS files, VST3 SDK, optional AAX SDK/validator, build state

On Windows, `pulp doctor` checks for `cl.exe` on `PATH`. If it cannot get a compiler version, it uses `vswhere.exe` to look for Visual Studio or Build Tools with the x64 or ARM64 C++ tools installed. The compiler check fails if neither lookup succeeds.

Mode-specific checks:
- **SDK mode**: verifies `pulp.toml`, the installed SDK path or cache, optional checkout hints, and build configuration for the external project
- **Source-tree mode**: verifies the active checkout, pinned external SDKs, LFS state, and build configuration for the repo/examples workflow

For AAX-specific setup details and download guidance, see [AAX Setup](../guides/aax.md).

Exit code is 0 if all checks pass, 1 if any fail.

`pulp doctor --versions` reports three versions and warns about mismatches.

- **CLI** — the version baked into the running `pulp` binary
- **Plugin** — read from `.claude-plugin/plugin.json` in the active
  repo (falls back to `~/.claude/plugins/pulp/plugin.json` for
  installed plugin layouts)
- **SDK** — the active project's SDK version, from `pulp.toml`
  (standalone projects) or `CMakeLists.txt` (source-tree mode)

A warning appears when the CLI is older than the project's SDK or falls
below the minimum required by a project or the Claude plugin. The report
still exits 0. Agents can read `findings` in `pulp doctor --versions --json`.

Run `pulp upgrade --check-only --json` with the intended Rust launcher.
Only proceed if `is_newer` is true and `latest` meets the reported version
requirements. Substitute that exact version for `X.Y.Z` in
`pulp upgrade --install --to X.Y.Z`. If the check fails or the available
release is too old, keep the installed CLI. The project's SDK pin stays
unchanged. See [upgrade](#upgrade) for older CLIs and offline checks.

Set the optional minimum in `pulp.toml` as shown below.

```toml
sdk_version = "0.24.0"
cli_min_version = "0.24.0"   # optional — warn if installed CLI is older
```

Untagged CLI builds (anything not matching `M.N.P` exactly) are
skipped silently, matching the design's forward-compatible
convention.

**Multi-project skew.** When `~/.pulp/projects.json`
contains registered projects, `pulp doctor --versions` lists each
project with its own SDK / `cli_min_version` pair and surfaces any
skew inline. Entries whose `path` no longer exists are shown with a
`(missing)` tag and a `pulp projects remove <path>` hint — we never
auto-prune; only explicit removal mutates the registry.

`--scan-parents` is an opt-in escape hatch for projects that were
never registered (for instance, a cloned example). It walks the
current directory's ancestor chain looking for `CMakeLists.txt`
files that invoke any `pulp_add_*` macro and surfaces those matches
in-line with a `(scanned)` tag. Ancestor hits are NOT added to the
registry — the design decision is "registry is authoritative,
ancestor scan is a diagnostic escape hatch."

If both a parent directory and a nested child directory contain a
`pulp_add_*` invocation, both appear in the report (deepest-first —
closest ancestor to the current directory comes first). Resolving
"which is the canonical project" is the user's call; the diagnostic
surfaces both so the ambiguity is visible.

`--json` emits the same information as a single JSON object with a
stable shape — `{"cli": {...}, "plugin": {...}, "plugin_min_cli":
{...}, "project_sdk": {...}, "projects": [{"path": ..., "sdk": {...},
"cli_min": {...}, "missing_on_disk": bool, "scanned": bool}, ...],
"findings": [...]}`. Scripts should use the `findings[]` array for
user-visible warnings; per-field semver fields carry
`comparable: true` only when they parse as pure `M.N.P`.
`plugin_min_cli` is populated from the plugin's `plugin.json`
`min_cli_version` field; absent in
older plugin builds.

#### `--validators`

`pulp doctor --validators` is a dedicated diagnostic that discovers the
three plugin-format validators `pulp validate` shells out to —
`auval`, `pluginval`, `clap-validator` — and verifies each candidate's
code signature is intact. It catches the failure mode where a binary
copied OUT of its `.app` bundle (commonly `/usr/local/bin/pluginval`
copied from `/Applications/pluginval.app/Contents/MacOS/`) retains a
signature claim that references peer files inside the bundle. macOS
amfid kills such a binary at launch with exit 137 and zero stderr —
the user has no diagnostic without already knowing this exists.

Per-validator output is one of:

- `OK auval: /usr/bin/auval (valid signature on disk …)`
- `FAIL pluginval: /usr/local/bin/pluginval — invalid Info.plist (plist or signature have been modified). Root-owned — sudo required.`
- `WARN clap-validator: not installed. Run `cargo install clap-validator`.`

`--fix` removes broken **user-owned** copies in place (counted in the
`Auto-fixed` summary). Broken **root-owned** copies are never
auto-elevated — the doctor prints a `sudo rm <path>` one-liner for the
user to run manually. `--fix --dry-run` previews the same actions
without mutating anything. `--fix` is a no-op on a fully healthy env.

Discovery walks each validator's well-known paths in priority order
(system path → cask app bundle → PATH lookup → `~/.cargo/bin`) and
stops at the first existing candidate. The first-existing path wins
deliberately: that's the binary the user's shell will dispatch, so
that's the copy `pulp validate` will SIGKILL on if it's broken.
Masking it with a healthy copy further down the list would defeat the
diagnostic.

Exit code is 0 only when every validator is Healthy. Missing validators
also contribute to a non-zero exit because a host without the validators
can't run `pulp validate` at all — the doctor must surface that.

`pulp validate` runs the same discovery as a preflight before launching
any validator. If any validator is in the Broken state, `pulp validate`
aborts with the exact remediation instead of letting amfid SIGKILL the
run mid-validation.

**FetchContent cache health.** `pulp doctor --caches` audits
the shared-source FetchContent cache that Pulp uses to avoid
re-cloning external SDKs across builds. The cache root is the same
path `pulp_register_fetchcontent_source` populates:

- macOS: `~/Library/Caches/Pulp/fetchcontent-src/`
- Linux: `$XDG_CACHE_HOME/pulp/fetchcontent-src/` (default `~/.cache/pulp/fetchcontent-src/`)
- Windows: `%LOCALAPPDATA%/Pulp/fetchcontent-src/`

Each cache entry is classified as one of:

| Status | Meaning | `--fix` action |
|--------|---------|----------------|
| `[ok]` | Healthy — entry exists and (if a symlink) target exists, cached REF matches the declared `pulp_register_fetchcontent_source(... REF ...)` in the active project's `CMakeLists.txt`. | (no-op) |
| `[!!] dangling-symlink` | Entry is a symlink whose target no longer exists. CMake's `FETCHCONTENT_SOURCE_DIR_*` override would fail at configure time. | `rm` the symlink — next configure refetches. |
| `[!!] stale-commit` | The directory name's REF suffix differs from the declared REF. The pin in `CMakeLists.txt` advanced but the user's old cache is still authoritative. | `rm -rf` the entry — next configure refetches. |
| `[!!] root-owned` | Entry is not user-writable (likely owned by root from a stray `sudo`). | Reported only; agent never tries to `sudo rm`. Manual: `sudo rm -rf <path>`. |

Exit code is 0 when every entry is `[ok]`, 1 otherwise. The same
discovery code runs as a preflight inside `pulp build` and `pulp test`
when a CMake reconfigure is needed — set `PULP_SKIP_CACHE_PREFLIGHT=1`
to bypass the gate (intended for sealed CI environments that can't
auto-heal).

`--caches --fix` removes only user-owned entries marked `[!!]
dangling-symlink` or `[!!] stale-commit`. Root-owned entries are
report-only by design — automatic `sudo` is out of scope so agents
don't silently elevate. `--caches --fix --dry-run` previews what
would be removed without touching the filesystem.

`--caches --json` emits a stable shape:
`{"cache_root": "...", "healthy": bool, "entries": [{"name", "path",
"status", "is_symlink", "resolved_target", "declared_ref",
"cached_ref", "dep_name", "reason", "remediation", "fixable"}, ...]}`.
The `status` field uses the lowercased label set above
(`healthy`, `dangling-symlink`, `stale-commit`, `root-owned`,
`unknown`).

### licenses

`pulp licenses <bundle-path> [--json] [--check]` reads the bundle's
`ThirdPartyNotices.json` and displays its companion `ThirdPartyNotices.txt`.
`--json` prints the generated document unchanged. `--check` returns a non-zero
status when `sdks_without_manifest` is non-empty. Unattributed targets are a build diagnostic and live in the build directory (`pulp-notices/<format target>/ThirdPartyNotices.report.json`), not in the bundle.

### projects

**Status**: usable

Manage the `~/.pulp/projects.json` registry. `pulp create` registers
new projects automatically on successful scaffold; these commands
exist so users can add projects created outside of `pulp create`
(clones, manual checkouts) and remove stale entries. Registry entries
are read by `pulp doctor --versions` to produce per-project skew
reports.

```bash
pulp projects list                       # show registered projects
pulp projects list --json                # machine-parseable JSON output
pulp projects add                        # register the current directory
pulp projects add ~/code/my-plugin       # register a specific directory
pulp projects remove ~/code/old-plugin   # forget a project by path
```

`--json` emits the same shape the Rust CLI port emits, so cross-binary consumers see byte-identical output. Schema: `{registry, projects: [{path, name, registered_at, missing_on_disk}]}`. `missing_on_disk` is `true` when the project directory has been deleted since registration.

The registry is a plain JSON file with one top-level `projects`
array; each entry has `path`, `name`, and `registered_at`. The
location is `$PULP_HOME/projects.json` (defaulting to
`~/.pulp/projects.json`). A missing registry file is treated as an
empty list — no first-run setup is required.

### project

**Status**: usable

Per-project SDK pin management. Pins a consumer project to a specific
Pulp SDK version, switches it back to floating mode, and records pin
undo batches at
`~/.pulp/bump-undo-<timestamp>.json` so mistakes are one command away
from recovery.

In standalone SDK-mode projects (`pulp.toml` present), the SDK pin is
`pulp.toml` `sdk_version`. `pulp project pin` updates that field and
the versioned `find_package(Pulp X.Y.Z ...)` line together. It does
not rewrite `project(NAME VERSION ...)`; that remains the app/plugin
product version. If `sdk_path` points at a managed Pulp SDK cache for
the old version, it is moved to the matching new cache path. Custom
`sdk_path` values are left alone and verified later by `pulp build`.

In legacy source-embedded projects, the command recognizes
`FetchContent_Declare(pulp ... GIT_TAG vX.Y.Z)`,
`pulp_add_project(NAME VERSION X.Y.Z ...)`, and
`project(NAME VERSION X.Y.Z ...)`.

```bash
pulp project pin                      # pin CWD project to CLI's own version
pulp project pin 0.32.0               # pin to explicit version (positional)
pulp project pin --to=0.32.0          # pin to explicit version (named)
pulp project pin --all                # iterate ~/.pulp/projects.json
pulp project pin --all --dry-run      # show plan without writing
pulp project pin --force-dirty        # skip the git-clean check
pulp project pin --allow-downgrade    # target older than current pin
pulp project pin --allow-cli-skew     # target newer than installed CLI
pulp project pin --allow-redundant    # ignore origin/main already-newer guard
pulp project pin --verify-builds      # build after pin; roll back on failure

pulp project unpin                    # set sdk_version = "latest"
pulp project unpin --dry-run          # show the unpin rewrite without writing

pulp project bump                     # deprecated alias for `pin`

pulp project undo                     # revert the newest batch
pulp project undo <timestamp>         # revert a specific batch
```

`pulp project bump` remains a deprecated alias for `pulp project pin`
through the compatibility window, but new docs and scripts should use
`pin`.

`pulp project unpin` preserves the `sdk_version` field and rewrites its
value to `"latest"`. That marker resolves to the newest installed SDK
under `~/.pulp/sdk/<x.y.z>/` on each rebuild.

**Cross-binary parity:** `pulp project pin` / `bump` and `pulp project undo` round-trip byte-exactly between the C++ and Rust CLI implementations. A pin written by one binary is correctly understood by the other binary's `undo`, including the optional `notes:[...]` field the Rust port emits. The C++ undo-batch parser silently skips unknown ARRAY / OBJECT fields it doesn't recognize so future schema additions don't desync the parser.

**Safety rails:** branch pins (`GIT_TAG main`) and SHA pins are
skipped with a diagnostic; dirty pin-bearing files are gated behind
`--force-dirty`; target older than current is gated behind
`--allow-downgrade`; target newer than the installed CLI is gated
behind `--allow-cli-skew`; worktrees where `origin/main` already pins
the target-or-newer SDK are skipped unless `--allow-redundant` is set;
and `--all` isolates per-project failures so one broken project
doesn't abort the rest. Running inside the Pulp source checkout is
refused because that is a framework release/version operation, not a
consumer project SDK bump.

Before changing a project pin, check [migration notes](#upgrade) with the
verified target release. The Rust project command does not print them.

Use `pulp upgrade --install` to replace the installed CLI tools. Use
`pulp sdk install --version X.Y.Z` to download an SDK and `pulp project pin`
only when the current project should select that SDK. Check the actual
selection with `pulp doctor --versions --json`.

### ci-host

**Status**: experimental

Optional, discoverable wrapper around `tools/ci/setup-ci-host.sh` for onboarding a
Mac as a Tart-VM CI host (install prereqs, create the local VM stores, register the
host-class runner label, optionally copy a golden in and run a one-shot validation
build). This is an **advanced/contributor path — never required**, and Shipyard
stays encouraged-not-mandated. The real work lives in the script; the command just
makes it discoverable and forwards flags.

```bash
pulp ci-host setup --class studio                   # minimum: register the studio host-class label
pulp ci-host setup --class studio --copy-from 'buildhost:/path/to/vms/pulp-build-runner:latest'
pulp ci-host setup --class studio --validate        # also run a one-shot VM build to prove it
pulp ci-host setup --help                           # full flag list (delegated to the script)
```

Common flags (forwarded verbatim to `setup-ci-host.sh`):

- `--class <name>` — **required** host class for the runner label (`studio`, `macbook`, `mini`, …)
- `--copy-from <ssh:path | path>` — rsync a golden in from another host/drive (sparse-safe)
- `--validate` — after setup, run one ephemeral VM build on the host-only label
- `--no-agent` — do everything except install/load the launchd agent

Runs from inside a Pulp checkout (it resolves `tools/ci/setup-ci-host.sh`). For the
from-scratch host recipe and gotchas, see
[mac-ci-host-setup.md](../guides/mac-ci-host-setup.md) and the `tart-ci` skill.

### macos

**Status**: experimental

Retarget just the macOS leg of a PR without disturbing the Linux/Windows matrix.
This is an operator command for cases where a PR should move between local,
Namespace, or GitHub-hosted macOS capacity.

```bash
pulp macos status --pr 1910
pulp macos retarget --pr 1910 --to local
pulp macos retarget --pr 1910 --to namespace
pulp macos retarget --pr 1910 --to github-hosted
```

`retarget` cancels in-flight macOS-bearing runs for that PR and dispatches
`build-macos.yml` on the selected runner pool. Branch protection is satisfied by
the latest workflow that publishes the required `macos` check. See
[local-ci.md](../guides/local-ci.md#per-pr-macos-retargeting-pulp-macos) for the
runner variables and operator workflow.

### overflow

**Status**: experimental

Configure the macOS overflow routing variables read by `build.yml`. This is a
repo-operator surface for deciding where new macOS jobs go when local capacity is
busy; it does not cancel in-flight jobs.

```bash
pulp overflow status
pulp overflow enable
pulp overflow enable --to '"macos-15"'
pulp overflow disable
pulp overflow threshold
pulp overflow threshold 1
```

`enable` sets the overflow target, `disable` sets the `local-only` sentinel for
future dispatches, and `threshold` gets or sets the busy-run count that trips
overflow. An unset overflow variable restores the hosted `macos-15` fallback;
it does not disable overflow. See
[local-ci.md](../guides/local-ci.md#pulp-overflow-operator-surface) for the
exact repository variables and rollback notes.

### deps

**Status**: experimental (Pulp source checkouts)

The toolchain pins that build Pulp itself, in `tools/toolchain/manifest.toml`.
Delegates to `tools/toolchain/deps.py`.

```bash
pulp deps check                       # every host tool that differs, with the fix
pulp deps check --format github       # ::warning:: annotations for Actions
pulp deps resolve                     # fetch what a build needs, once, then report
pulp deps update cmake --to 4.3.4     # move one pin and print what changed
pulp deps update shipyard --to v0.270.0
```

`check` exits 0 when everything matches or the manifest is in warn mode, 1 for a
difference in enforce mode, and 3 when it cannot read the expected versions.
`resolve` runs `setup.sh --deps-only`, then `npm ci` for each lockfile directory
whose `node_modules` differs, then `check`; it never installs a host tool and
names the command that does. `update` regenerates the mise lock with the pinned
mise (found from the manifest, or `--mise <path>`), never commits, pushes or
installs, and restores every file if a step fails. See
[mise](../guides/mise.md#checking-your-environment).

### ci-local

**Status**: legacy (prefer [Shipyard](https://github.com/danielraffel/Shipyard))

> **Note:** For most CI workflows, use `shipyard run` for validation and `shipyard pr` for PR creation/shipping/tracking instead of `pulp ci-local`. Shipyard is Pulp's primary CI tool and provides the same target matrix with evidence-gated merges. `pulp ci-local` remains available as an advanced fallback while legacy workflows are still supported.

Local-first CI control plane for Pulp. This is the shared operator surface for:

- machine-global local/SSH queueing
- exact-SHA validation on this Mac and configured hosts
- deliberate GitHub Actions dispatch/status when cloud orchestration is needed

```bash
pulp ci-local run
pulp ci-local run --smoke
pulp ci-local check 123
pulp ci-local status
pulp ci-local cleanup
pulp ci-local cleanup --dry-run
pulp ci-local cleanup --apply
pulp ci-local cloud workflows
pulp ci-local cloud defaults
pulp ci-local cloud history
pulp ci-local cloud compare build
pulp ci-local cloud recommend build
pulp ci-local cloud run build feature/my-branch
pulp ci-local cloud run build feature/my-branch --provider namespace
pulp ci-local cloud run build feature/my-branch --provider namespace --macos-runner-selector-json '"namespace-profile-big-apple"'
pulp ci-local cloud run build feature/my-branch --provider namespace --macos-runner-selector-json '"nscloud-macos-tahoe-arm64-6x14"'
pulp ci-local cloud run docs-check feature/my-branch --provider namespace --wait
pulp ci-local cloud run docs-check feature/my-branch --provider namespace --runner-selector-json '"namespace-profile-big-apple"'
pulp ci-local cloud namespace doctor
pulp ci-local cloud namespace setup
pulp ci-local cloud status latest --refresh
```

Local queue commands:

- `run` — queue validation and wait for completion
- `check` — queue validation for an existing PR
- `ship` — push, open PR, queue CI, merge on green
- `enqueue` / `drain` / `bump` / `cancel` — queue management
- `logs` / `evidence` / `status` — saved results and operator visibility
- `cleanup` — inspect or prune retained local-CI artifacts; dry-run by default,
  `--apply` is blocked while jobs are running, and `--include-prepared` also
  removes cached build/install state that later reruns will rebuild

Cloud companion commands:

- `cloud workflows` — list the GitHub workflows and supported runner providers known to this checkout
- `cloud defaults` — show the effective workflow/provider defaults plus where current selector values came from (local config versus repo-variable fallback)
- `cloud history` — show recent tracked cloud runs plus any configured billing-period rollup
- `cloud compare [workflow]` — compare observed cloud providers for one workflow using recorded history, including latest success timing
- `cloud recommend [workflow]` — recommend a cloud provider from recorded history
- `cloud run [workflow] [branch]` — dispatch a GitHub Actions workflow by branch; `docs-check` accepts `--runner-selector-json`, while `build` also accepts one-off `--linux-runner-selector-json`, `--windows-runner-selector-json`, and `--macos-runner-selector-json` overrides for per-leg routing
- `cloud status [dispatch-id|latest]` — show tracked GitHub run state plus queue-delay/elapsed timing when available; Namespace-backed runs also report provider runtime/machine-shape truth when `nsc` can match the instances; `--refresh` re-queries GitHub for the selected run
- `cloud namespace doctor` — verify that `nsc` is installed, login is valid, and the current workspace is visible
- `cloud namespace setup` — thin wrapper that runs `nsc login` if needed and then shows the same Namespace status

Current cloud scope:

- GitHub Actions remains the orchestrator
- `docs-check` is the first runner-provider pilot and supports `github-hosted` and `namespace`
- `build` now also supports `github-hosted` and `namespace`; the default cloud
  build covers Linux and Windows only so macOS can stay local-first
- `docs-check` can use an explicit `--runner-selector-json` override or a docs-check-specific local config default before falling back to the repo Namespace selector variable
- `build` can take Linux/Windows Namespace selectors from the local config keys
  `github_actions.workflows.build.providers.namespace.linux_runner_selector_json`
  and `.windows_runner_selector_json`, or from the repo variables
  `PULP_NAMESPACE_BUILD_LINUX_RUNS_ON_JSON` and
  `PULP_NAMESPACE_BUILD_WINDOWS_RUNS_ON_JSON`
- macOS Namespace is opt-in for `build`: set
  `--macos-runner-selector-json` for a one-off run, or set
  `github_actions.workflows.build.providers.namespace.macos_runner_selector_json`
  locally or `PULP_NAMESPACE_BUILD_MACOS_RUNS_ON_JSON` if you want an explicit
  macOS Namespace validation run
- selector overrides can use either a Namespace profile label like
  `"namespace-profile-generouscorp-macos"` or a direct machine label like
  `"nscloud-macos-tahoe-arm64-6x14"`
- that selector must point at a real macOS-capable Namespace profile: GitHub
  labels and matrix names alone do not prove the underlying OS, so a Linux
  Namespace profile can appear as a macOS leg while actually executing on Linux
- if macOS should remain local by default, keep the shared macOS selector unset
  and use `--macos-runner-selector-json` only for one-off cloud validation runs
- if you plan to use the Namespace provider, install the `nsc` CLI and run `nsc login` first; that is the recommended operator setup path for this phase
- VM/SSH target configuration and Namespace provider configuration remain separate: local/SSH hosts stay in the normal local CI target config, while Namespace routing and login state live behind the `cloud namespace` helper surface
- `validate` and `sanitizers` remain `github-hosted` only in this phase
- cloud dispatch records are persisted beside local CI state, but they do not enter the local queue
- `status` includes recent tracked cloud summaries without contacting GitHub; use `cloud status --refresh` when you want live GitHub state
- tracked cloud runs now persist queue-delay and elapsed-duration timing so later comparison commands can report real provider speedups instead of ad hoc estimates
- estimated cost reporting is optional and local-config driven; every derived number is labeled `estimated; verify provider pricing`
- provider-reported billing totals are opt-in and off by default; when enabled,
  Pulp shows them separately from tracked-run estimates because they are repo-wide
  current-period figures
- if the provider CLI does not expose billing totals, Pulp still reports runtime and machine shape instead of inventing invoice truth
- `status` also reports the current local-CI footprint for bundles, prepared state, logs, results, and tracked cloud runs
- `cleanup` supports the operator-facing retention workflow: inspect reclaimable space first, then re-run with `--apply` only when no local CI job is active

Namespace profile setup note:

- `nsc` is enough for login verification and instance/history inspection, but
  GitHub Actions runner-profile creation is still a Namespace dashboard step in
  this phase
- create new profiles under `GitHub Actions -> Profiles`
- the UI profile name omits the GitHub selector prefix; for example a profile
  shown as `generouscorp-macos` is referenced from Pulp as
  `"namespace-profile-generouscorp-macos"`
- for ad hoc runs, Namespace also supports direct machine labels without a saved
  profile, for example `"nscloud-macos-tahoe-arm64-6x14"`
- after creating a one-off macOS profile, validate it with:
  `pulp ci-local cloud run build <branch> --provider namespace --macos-runner-selector-json '"namespace-profile-generouscorp-macos"'`
- confirm the backing shape with `nsc instance history --all -o json`; a valid
  macOS profile should report `shape.os = "macos"` and
  `shape.machine_arch = "arm64"`

### harness

Run the catalog coverage harness and deterministic visual snapshot harness. Coverage mode delegates to `tools/harness/verifier.py` and compares `compat.json` support claims against machine-derived oracles. Visual mode delegates to `tools/harness/visual/runner.py` and compares fixture-declared JSON or PNG captures against checked-in goldens.

```bash
pulp harness --surface=yoga
pulp harness coverage --surface=yoga
pulp harness --all
pulp harness --surface=yoga --json
pulp harness --surface=yoga --no-docs
pulp harness visual --verify --all
pulp harness visual --verify --all --actuals-dir build/visual-actuals
pulp harness visual --generate --surface=yoga --entry=yoga/box-sizing
```

By default, coverage mode writes `build/harness-coverage-<sha>.json`, `build/harness-coverage.md`, and `docs/reports/harness-coverage.md`. Use `--json` for stdout-only machine output. Coverage JSON includes `validation_routes` per surface for supported entries with a typed validation route, legacy test reference, or explicit exclusion. It also includes `visual_coverage`, counted from typed runtime fixture refs that resolve to checked-in goldens; `visual_pass` remains as a compatibility alias.

Visual mode requires the `pulp-test-visual` target to be built first. Use `--build-dir` or `--binary` when the binary is not under the default `build/` or `build-visual/` directories. Fixture metadata decides whether a golden is semantic JSON or raster PNG. JSON snapshots use tolerance-aware semantic diffs; PNG snapshots use exact-byte comparison on the canonical raster lane. When verification fails, pass `--actuals-dir build/visual-actuals` to write failed actual JSON/PNG captures under `build/visual-actuals/<surface>/<fixture>.<json|png>` for inspection or artifact upload.

### bake

Freeze a graph into a signed, distributable `.pulpbake` artifact, and verify one.

```bash
pulp bake myrack.pulpgraph -o myrack.pulpbake --sign-key signing.key
pulp bake verify myrack.pulpbake --trust signing.key
```

`bake` loads the `.pulpgraph`, prepares it, freezes it through the bake lowering,
and signs it with Ed25519. A graph that isn't self-contained (a hosted plugin
node, a MIDI/automation/sidechain lane, or a non-opted-in Custom type) is refused
with the specific reason and a non-zero exit. `verify` checks the signature and
runs the bounded parse against a `--trust` key set — it never executes the plan
or loads custom state. Key handling reuses the reload-trust key file, the same
path `ship swap-pack` uses.

Baking refuses hosted Plugin nodes, so `pulp bake` never loads a plugin: each
plugin node in the input stays an unresolved placeholder (no library the file
names is opened) and the lowerability check reports it.

### ship

**Status**: experimental

Signing and packaging subcommands.

```bash
pulp ship sign --identity "Developer ID Application: ..."
pulp ship sign --identity "..." --entitlements path/to/entitlements.plist
pulp ship sign --identity "..." --path MyApp.app   # sign one explicit artifact
pulp ship package --version 1.0.0
pulp ship package --version 1.0.0 --allow-dev-build  # ship build/ as it is instead of building build-ship/
pulp ship check                                     # signing status + the release-artifact forbidden-marker scan
pulp ship check --skip-artifact-scan               # signing status only
pulp ship swap-pack --bundle ui/ --plugin-id com.you.synth   # sign a hot-reload UX bundle (caps inferred; key from keychain)
pulp ship doctor                                   # make signing non-interactive (no keychain/1Password prompt)
pulp ship notarize --path MyApp-1.0.dmg --api-key ~/key.p8 --api-key-id ABC --api-issuer <uuid>
pulp ship notarize --path MyApp-1.0.dmg            # notarize + staple one artifact
pulp ship notarize --dry-run                       # print resolved argv, no submit
pulp ship release --pkg --identity "..." --installer-identity "..."
pulp ship share MyApp.app --identity "..."         # one-shot: sign+notarize+verify
pulp ship appcast --url https://example.com/MyApp-1.0.pkg --version 1.0.0
pulp ship appcast --url artifacts/MyApp-1.0.pkg --download-url https://example.com/MyApp-1.0.pkg --sign-key-file ~/.config/pulp/secrets/sparkle/myapp_ed25519 \
  --build-number 1.0.0 --notes-html-file artifacts/notes.html --full-release-notes-url https://example.com/releases/1.0.0
pulp ship auv3-xcodeproj MyPlugin --sdk iphonesimulator --dry-run
```

**Subcommands**:

| Subcommand | What it does |
|------------|-------------|
| `sign`     | Code-sign all built plugin bundles (VST3, CLAP, AU), or one `--path` artifact |
| `notarize` | Submit packaged artifacts to Apple notarytool (macOS); prefer `release` or `--path` with `.pkg`, `.dmg`, or `.zip` |
| `package`  | Create macOS `.pkg`/`.dmg`, Windows NSIS, Linux `.deb`/`.tar.gz`, or Android APK/AAB packages in `artifacts/`. On macOS each AU/VST3/CLAP bundle ships as a copy with local symbols stripped (`strip -x`) and re-signed (`--identity`, or ad hoc for an unsigned build); a dSYM of the unstripped executable is written first to `artifacts/symbols/<FORMAT>/<bundle>.dSYM` for crash symbolication, and the build output keeps its symbols. The stripped copy is re-signed with the original's entitlements unless `--entitlements` names a file. `--keep-symbols` opts out |
| `release`  | macOS one-command pipeline: sign → package → **notarize the .pkg/.dmg it builds** → staple. `--entitlements <plist>` is passed to both the sign and package stages |
| `share`    | One-shot for sharing a single artifact: sign → wrap `.app` in DMG → notarize → staple → Gatekeeper-verify |
| `appcast`  | Generate a Sparkle-compatible appcast feed from a package URL or local artifact |
| `auv3-xcodeproj` | Generate an Xcode project for an AUv3 target (macOS) |
| `check`    | Check signing status of built desktop plugins or Android APK/AAB artifacts |
| `doctor`   | Make signing+notarization non-interactive (no keychain/1Password prompt): self-heal the dedicated signing keychain, require the full partition list, prove a real timestamped signing operation, and validate the file-based `.p8` notary key. Run automatically as a mandatory fail-closed preflight by `sign`; failure stops before production `codesign`. |

**Release-artifact scan.** `sign`, `package` and `check` run
`tools/cmake/PulpReleaseArtifactScan.cmake`, the one scanner behind every
"a release artifact must not contain X" check, over the native binaries of the
bundles they are about to sign, package or report on. The gates come from what
the build directory's `CMakeCache.txt` and the installed SDK's
`sdk-provenance.json` prove (`PULP_TRACING=OFF` forbids the Perfetto markers,
`PULP_DEV_BUILD=OFF` the dev environment hooks and the reload watcher,
`PULP_DEV_BRIDGE_EXEC=OFF` or an SDK whose provenance says `bridge_exec: false`
the shell exec bridge, `PULP_ENABLE_JS=OFF` the JS engine; an official release
SDK's `profile: official-release` proves the dev-environment, reload-watcher
and exec-bridge gates for everything linked against it). A hit refuses the step with the
scanner's report naming the marker; `--skip-artifact-scan` overrides it with a
loud warning. A scan that cannot reach a verdict (a symlink or unreadable
artifact, a path carrying `;`, a scanner that failed to start or found no
evidence source) also refuses, as `scan-error`, so a dirty binary and a scan
that did not happen are never confused. A build that recorded none of those
options, a build dir without a cache, a project whose SDK does not install the
scanner, or a Windows host (the scanner needs a POSIX shell and `nm`) is
skipped, and the command says which. `check --json` reports the verdict as
`artifact_scan` (`clean`, `forbidden-marker`, `scan-error`, `overridden` or
`skipped`). The scanner is the
same one the build's ctests run over the SDK libraries, the CLI and the fixture
plug-in; this runs it on the bytes that leave the machine.

`doctor` materializes a dedicated signing keychain authorized for `codesign` (so the login keychain / 1Password is never consulted) and validates a file-based App Store Connect `.p8` notary key. `--check-online` also proves the `.p8` against Apple (read-only) and refreshes the optional `pulp-notary` keychain profile; `--print-env` emits resolved identity/keychain handles (no secret values). Secrets live in `~/.config/pulp/secrets/` (`keychain.env` + `notary.env`), never in the repo; same-named env vars override the files. No build directory is required.

`ship` runs in a Pulp source checkout or in an SDK consumer project (`pulp.toml`, no `core/`); both package from `<project>/build`. The signing preflight (`tools/scripts/ensure_signing_ready.sh` in a checkout) and the default entitlements (`ship/templates/entitlements.plist`) come, in a consumer project, from the selected SDK's `share/pulp/ship/`. An SDK installed before that directory existed has neither, and `ship doctor` / `ship sign` name the missing path.

`sign` requires `--identity`. The default entitlements file is `ship/templates/entitlements.plist` (from the SDK in a consumer project).
`sign` and `share` check the entitlements they are about to apply before any signing preflight or `codesign` runs. `com.apple.security.cs.allow-jit` is the approved JIT entitlement; a file that asks for `allow-unsigned-executable-memory` or `disable-executable-page-protection` without it is refused. When the build directory's `CMakeCache.txt` selects a JIT JS engine (`PULP_JS_ENGINE=v8` or `jsc`), an app (`.app`, `.appex`, or a bare executable via `--path`) must grant `allow-jit`, because the hardened runtime would let it sign and then stop the engine from mapping JIT pages. Plug-in bundles (`.vst3`, `.component`, `.clap`) run under their host's entitlements, so the default entitlements, which grant no JIT, are correct for them. The AUv3 build renders per-engine files under `build/AUv3/`.
`--path` signs exactly one explicit desktop artifact instead of scanning the build dirs:
macOS `.app`/`.dmg`/plugin bundles, or Windows `.exe`/plugin bundles. `.pkg`
installers are signed at creation time with a Developer ID **Installer**
identity, not here.

`package` creates per-format `.pkg` files using `pkgbuild` on macOS, or `.dmg` files with `--dmg`. On Windows, it packages VST3/CLAP bundles as an NSIS `.exe` installer; `--per-user` switches plugin destinations to `%LOCALAPPDATA%\Programs\Common\...`, and plugin-only installers do not create Start Menu shortcuts. On Linux, it packages VST3/CLAP/LV2 bundles as a `.deb` using `dpkg-deb`, with a `.tar.gz` fallback when `dpkg-deb` is unavailable. If no Linux plugin bundles are present, it reports `no VST3/CLAP/LV2 plugins found` instead of creating an empty macOS-style artifact summary. On macOS, `package` exits 1 when any installer fails to build (each failure prints a `FAILED` line) or when it finds nothing to package, so `release` and scripts can rely on the exit code. For Android, `--target android` runs the Gradle package flow and copies APK/AAB outputs into `artifacts/`.

For notarization, prefer `pulp ship release` for the end-to-end sign/package/notarize flow, or `pulp ship notarize --path <artifact>` for one packaged upload container (`.pkg`, `.dmg`, or `.zip`). Raw `.app` bundles are rejected with a pointer to `share`; raw plugin bundle directories should be packaged before distribution.

`appcast` writes `artifacts/appcast.xml` by default, or the path passed with `--output`. It appends the newest item to an existing feed when one parses, defaults `--version` to `0.1.0`, accepts optional `--notes`, `--title`, and `--min-os`, and records a local artifact's file size when `--url` points at a readable path. `--download-url` overrides the enclosure URL written to the feed, so a local artifact can be signed while Sparkle downloads from the public URL. The file served from `--download-url` must be byte-identical to the local artifact passed as `--url`, because the feed length and Ed25519 signature are computed from the local bytes. With `--output`, `appcast` also runs outside a Pulp source tree (an SDK consumer's repo) and needs no build directory. `--sign-key` computes a Sparkle Ed25519 signature only for local artifact paths; remote URLs fail closed instead of emitting an unsigned feed that looks signed. Prefer `--sign-key-file <file>` (Sparkle's `generate_keys -x` format, one line of base64) so the private key never appears in the process list; `--sign-key` takes the key itself and the two are mutually exclusive.

For Sparkle 2 installer-package updates, a `.pkg` / `.mpkg` download URL gets `sparkle:installationType="package"` automatically (`--installation-type auto|package|none` overrides it); Sparkle installs such an update with `/usr/sbin/installer` after an administrator prompt. `--build-number` sets `sparkle:version`, the value Sparkle compares against the app's `CFBundleVersion` (it defaults to `--version`). `--notes-html-file` embeds that HTML as the item's `<description>`, which Sparkle shows as "What's New"; it is preferred over `--release-notes-url` for notes hosted as GitHub release assets, which are served as downloads rather than pages. `--full-release-notes-url` adds the "Version History" link, `--channel` puts the item on a named Sparkle channel, and `--pub-date` fixes the RFC 2822 date for reproducible feeds. Re-running for a version already in the feed replaces that entry, and a build number that is not newer than one the same channel already offers is refused.

#### `pulp ship share` — one-off "sign it for a friend"

`share` is the opinionated, single-command path for handing a build to someone
without running the full release pipeline. Point it at a `.app`, `.dmg`, or
`.pkg`:

```bash
pulp ship share MyApp.app --identity "Developer ID Application: Name (TEAMID)"
pulp ship share MyApp.app --identity "..." --output dist --entitlements entitlements.plist
pulp ship share MyApp.app --dry-run        # print the plan, do nothing
```

For a `.app` it code-signs (hardened runtime + secure timestamp), wraps it in a
DMG under `artifacts/`, signs the DMG, notarizes + staples it, then runs the
exact `spctl -a -t open --context context:primary-signature` check Gatekeeper
performs on download. A green result means the recipient will **not** see
"Unnotarized Developer ID". Notarization credentials resolve through the same
chain as `pulp ship notarize` (App Store Connect API key preferred). `.dmg`
inputs skip the wrap step; `.pkg` inputs are assumed already installer-signed
and are only notarized + verified.

For `.app` inputs, use `--output <dir>` to choose where the generated DMG lands
instead of `artifacts/`, and `--entitlements <plist>` to override the default
app-signing entitlements. Inspector-capable apps must also pass
`--ship-inspector`; apps that include `runtime.eval` additionally require the
distinct `--ship-inspector-runtime-eval` acknowledgement. `share` scans the
app executable against its adjacent capability sidecar before signing. For a
prebuilt `.dmg` or `.pkg`, it mounts or expands the container and applies the
same scan to every contained standalone app before accepting the flags.

`release --dmg`/`--pkg` notarizes and staples the distributable it produces, so
the artifact it leaves in `artifacts/` is Gatekeeper-ready, not merely signed.

`auv3-xcodeproj` generates a separate CMake Xcode build directory for a project
that contains an AUv3 target. `--sdk` accepts `iphonesimulator`, `iphoneos`, or
`macosx`; default output is `build/xcode/<target>-<sdk>`. The generated build
hint targets `<target>_AUv3`. Use `--dry-run` to print the CMake invocation and
build hint without requiring Xcode. For the macOS lane, the generated project
also contains the runnable containing-app target `<target>_AUv3Host`.

#### `pulp ship notarize`

Two credential lanes are supported. The App Store Connect API key flow is
preferred (Apple's modern, scope-controlled path); the legacy Apple-ID +
app-specific-password flow remains as a fallback for existing users.

**Preferred — App Store Connect API key** (`xcrun notarytool submit
--key/--key-id/--issuer`):

| Flag             | Env var                  | notary.env key             |
|------------------|--------------------------|----------------------------|
| `--api-key`      | `PULP_NOTARY_KEY_PATH`   | `PULP_NOTARY_KEY_PATH`     |
| `--api-key-id`   | `PULP_NOTARY_KEY_ID`     | `PULP_NOTARY_KEY_ID`       |
| `--api-issuer`   | `PULP_NOTARY_ISSUER_ID`  | `PULP_NOTARY_ISSUER_ID`    |

**Legacy** (`xcrun notarytool submit --apple-id/--team-id/--password`):

| Flag            | Env var          | config.toml             |
|-----------------|------------------|-------------------------|
| `--apple-id`    | `PULP_APPLE_ID`  | `signing.apple.apple_id`|
| `--team-id`     | `PULP_TEAM_ID`   | `signing.apple.team_id` |
| `--password`    | —                | `signing.apple.password` (default `@keychain:AC_PASSWORD`) |

**Resolution precedence** (highest wins): CLI flag → environment variable →
`~/.config/pulp/secrets/notary.env` (override path via `PULP_NOTARY_ENV` or
`--env-file <path>`) → `~/.pulp/config.toml` (legacy fields only).

The ASC lane wins when all three pieces resolve. Otherwise the legacy lane
applies when `--apple-id` + `--team-id` resolve. If neither lane is complete,
the command prints both setup recipes and exits non-zero.

Other flags: `--staple` (skip submission, staple already-notarized bundles),
`--dry-run` (print the resolved `xcrun notarytool` argv and exit 0; never
contacts Apple — useful in CI and for verifying credential resolution).

### pr

**Status**: usable

Create, validate, and merge a PR through the canonical ship flow.

`shipyard pr` is the primary "ship this" orchestrator referenced by the CI
skill. `pulp pr` remains a compatibility wrapper that delegates to
`shipyard pr` by default, with explicit `github` and `manual` workflows for
humans who opt out of Shipyard in their local checkout. Use `--native` only
for diagnostics when debugging the CLI-side fallback path. Natural-language
triggers in agent conversations
("push to main", "ship this", "ship it", "we're done", "merge this",
"push it", "run CI", "push a PR") all route here — see the
[CI skill](../../.agents/skills/ci/SKILL.md) (`.agents/skills/ci/SKILL.md`)
for the authoritative trigger list.

```bash
shipyard pr
pulp pr
pulp pr --base origin/main
pulp pr --title "feat(cli): document pulp pr and sync CI policy"
pulp pr --workflow github
pulp pr --workflow manual
pulp pr --no-ship
pulp pr --no-push
pulp pr --dry-run

# Fallback when the local `pulp` binary is broken (for example wgpu
# dylib load failure). Equivalent for the default ship cycle:
shipyard pr
```

Flags:

| Flag | Description |
|------|-------------|
| `--base <ref>` | Diff base (default: `origin/main`) |
| `--title <s>` | PR title (default: tip commit subject) |
| `--workflow <m>` | One-shot workflow override: `shipyard`, `github`, or `manual` |
| `--no-ship` | Diagnostics-only native fallback flag; do not use as the normal PR path |
| `--no-push` | Stop after bump commit; do not push or create PR |
| `--dry-run` | Print the plan without executing steps |
| `-h`, `--help` | Show help |

Notes:

- Default behavior is shim delegation to `shipyard pr` — the single source
  of truth for ship orchestration. Do not treat `gh pr create` + `shipyard ship`
  as a substitute; that sequence bypasses the skill-sync and version-bump
  gates and can leave a PR outside Shipyard's tracked state.
- The PR workflow is resolved in this order: `--workflow`, then
  `PULP_PR_WORKFLOW`, then `~/.pulp/config.toml` `[pr] workflow`, then the
  default `shipyard`.
- `github` means direct GitHub CLI mode through `gh`; it requires an installed
  and authenticated `gh` and does not create Shipyard tracking state.
- `manual` prints the intended commands and exits before pushing or creating a
  PR. It is for people who want to use the GitHub UI, forks, or other tooling.
- `shipyard` is intentionally not silently downgraded to `github` when the
  Shipyard binary is missing. Install the pinned source-checkout tool with
  `./tools/install-shipyard.sh`, or choose another workflow explicitly.
- `--native` runs an in-CLI fallback that performs the same gates + PR flow
  without delegating to Shipyard. Diagnostic use only.
- Direct `gh pr create` is an explicit emergency/manual bypass only. If used,
  document the Shipyard tracking gap and reconcile by resuming or re-shipping
  through Shipyard when possible.
- For the canonical list of natural-language ship triggers and the full
  policy, see the [CI skill](../../.agents/skills/ci/SKILL.md)
  (`.agents/skills/ci/SKILL.md`).

### docs

**Status**: usable

Browse local documentation and status manifests. Reader subcommands read from local files in `docs/` only -- no web calls. Build subcommands invoke the local docs tooling.

```bash
pulp docs                         # Show help
pulp docs index                   # List available docs
pulp docs search <query>          # Search docs for a string
pulp docs open <slug>             # Print a doc by slug
pulp docs show support <thing>    # Look up support status
pulp docs show command <name>     # Look up a CLI command
pulp docs show cmake <name>       # Look up a CMake function
pulp docs show style              # Show code style rules
pulp docs check                   # Validate docs consistency
pulp docs build-site              # Generate the static docs site
pulp docs build-api               # Generate API reference docs
```

**Subcommands**:

| Subcommand | What it does |
|------------|-------------|
| `index` | Print a readable list of available docs from `docs-index.yaml` |
| `search <query>` | Case-insensitive search across all Markdown files in `docs/` |
| `open <slug>` | Resolve slug via `docs-index.yaml` and display the file |
| `show support <thing>` | Look up platform/format/subsystem support from `support-matrix.yaml` |
| `show command <name>` | Look up a CLI command from `cli-commands.yaml` |
| `show cmake <name>` | Look up a CMake function from `cmake-functions.yaml` |
| `show style` | Display style rules from `style-rules.yaml` with links to policy docs |
| `check` | Validate docs consistency: manifest links, index completeness, status vocabulary, module dependencies vs CMake |
| `build-site` | Generate the static docs site through MkDocs |
| `build-api` | Generate API reference docs through Doxygen |

### design

**Status**: experimental

Launch the local AI-powered design tool used for token, shader, and style iteration.

```bash
pulp design
pulp design path/to/design-tool-core.js
pulp design --script path/to/design-tool-core.js
pulp design --build-dir /tmp/pulp-design-parity-build
```

`pulp design` now configures/builds `pulp-design-tool` on demand before launch. When run inside
a Pulp checkout it loads `examples/design-tool/design-tool-core.js` from that checkout. It builds in
that checkout's `build/` when that is already configured with Pulp's own UI, and otherwise in
`build-design/`, configured with `-DPULP_UI_FROM_VELLUM_IN_TREE=OFF`, because the tool cannot be
built on Vellum's UI. The design-tool UI is split across `design-tool-*.js`
concern modules; the entry module is the path you pass, and the host loads its sibling modules in
order from the same directory.

Use `--script` to point at a different JS entry, and `--build-dir` when you are working from a
nonstandard build tree such as a separate worktree build directory.

When run outside a Pulp checkout, `pulp design` can currently auto-bind only when the CLI
binary lives inside a Pulp build tree such as `.../build/pulp` (Rust) with its
`.../build/tools/cli/pulp-cpp` delegate. Generic PATH-installed or symlinked CLI setups
are not fully SDK-mode aware yet; use `--build-dir` and `--script` explicitly in split
layouts where the project repo and the Pulp SDK live in different directories.

The selected build environment is the authority for supported behavior. `pulp design` prints the
chosen root, build dir, and script path so the provenance is explicit.

In an SDK whose UI comes from Vellum (`PULP_UI_FROM_VELLUM_IN_TREE`), the offline verbs forward
their arguments and exit status to `vellum design`, found the way [`pulp ui`](#ui) finds the Vellum
CLI: `lint` and `diff` become `md-lint` and `md-diff`, and `compile`, `lint-adherence`, `record`,
`gallery`, `tweak`, `handoff` and `variants` keep their names. Vellum's `gallery` lists cards
(with `--no-render` or `--json`) but does not render them yet, so the card images `pulp design
gallery` drew are not there. The live design tool is retired there; `pulp design` with no verb exits
2 and points to `vellum dev`.

The design tool chat now supports provider/model-aware local execution in the UI.
The current app exposes a provider selector (`Claude`, `Codex`), a model selector,
and a reasoning-effort selector for Codex/OpenAI models.

### design-debug

**Status**: experimental

Run the before/after/diff harness for design-chat prompts. This is the
automation/debug companion to `pulp design`.

```bash
pulp design-debug --prompt "make the gain knob look like macOS 7" --target k1
pulp design-debug --prompt "design a cyberpunk interface for a modern synth plugin" --target all --provider claude --model claude-sonnet-4-6
pulp design-debug --prompt "make the gain knob look like a precision analyzer control" --target k1 --provider codex --model gpt-5.4 --reasoning-effort xhigh
pulp design-debug --prompt "warm analog EQ" --target all --response-file saved-response.json
pulp design-debug --prompt "make the gain knob look like premium brushed aluminum" --target k1 --capture-backend live-gpu
```

Artifacts are written by default under `build/design-debug/`:
- `*-before.png`
- `*-after.png`
- `*-diff.png`
- `*-target-before.png`, `*-target-after.png`, `*-target-diff.png` for targeted runs
- `*-prompt.txt`
- `*-response.txt`
- `*-debug-state.json`
- `*-apply-summary.txt`
- `*-report.json`
- `latest-report.json`
- `latest-run.json`
- `runs.jsonl`

The JSON report records:
- `provider`, `model`, `reasoning_effort`
- `target` and `target_bounds`
- `target_region`, `target_region_source`, and target-only diff stats (`target_diff_pixels`, `target_diff_pct`) when a widget target is selected
- `debug_state` from the design tool (`changedColors`, `changedDimensions`, `widgetLookIds`, summary, request text)
- the exact `ai_command` or live `driver_command` used for local execution
- screenshot-diff stats (`similarity_pct`, `diff_pixels`, `mean_error`)

Useful flags:
- `--provider claude|codex`
- `--model <name>`
- `--reasoning-effort low|medium|high|xhigh`
- `--capture-backend skia|coregraphics|live-gpu`
- `--response-file <json-or-text>` to replay a saved model response without calling AI
- `--script <path>` to load a custom design-tool JS file
- `--design-tool-bin <path>` to point `live-gpu` runs at a built `pulp-design-tool`
- `--output-dir <dir>` to redirect artifact output
- `--width`, `--height`, `--scale` to control the render size
- `--delay-ms`, `--after-delay-ms` to control baseline/post-apply capture timing in `live-gpu` mode
- `--ai-cli <template>` to override the local AI command template

Backend behavior:
- The default `--capture-backend skia` path renders through an offscreen Skia surface,
  so widget SkSL is present in the `before`/`after` images and the report records
  `render_backend: "skia-headless"` with `widget_sksl_render_supported: true`.
- `--capture-backend live-gpu` drives the real `pulp-design-tool` app in automation
  mode, captures before/after images from the actual Skia/Graphite presentation path,
  and records `render_backend: "skia-live-gpu"` with `sksl_gpu_supported: true`.
- `--capture-backend coregraphics` is still available for comparison, but it does not
  faithfully render custom widget SkSL.

Remaining limitation:
- `skia` and `coregraphics` still validate headless render paths, not the live app.
  Use `live-gpu` when you need proof from the actual design-tool renderer.

In a build whose UI comes from Vellum (`PULP_UI_FROM_VELLUM_IN_TREE`), this command runs
`vellum design-debug` with the same options, found the way [`pulp ui`](#ui) finds the Vellum CLI.
Inside a checkout, `--script` still defaults to `examples/design-tool/design-tool-core.js`.

### graph

`pulp graph validate FILE --json` checks a saved `.pulpgraph` and returns
`valid`, a stable `code`, and graph counts. Invalid input exits nonzero with
a typed `code` and a diagnostic `message`. `inspect` and `explain`
report the graph shape without running plugin code. `fmt` rewrites the file in
canonical JSON form and is byte stable on repeated runs; `canonicalize` remains
an alias. Formatting refuses unresolved plugin nodes or rejected plugin state.
With `--json`, a successful `fmt` prints `{"valid":true,"code":"Ok"}` and a refusal
prints a typed error (`unresolved_node`, `RestoreFailed` or a save code).

#### Graph `--json` codes

For graph and notation files the CLI reports the same code name the C++ API
returns for the same file (`GraphPatchDiagnostic::Code`, spelled by
`graph_patch_code_name`); it never renames them. The success code is `Ok` for
`validate`, `fmt` and `render`. A test feeds one set of bad inputs to the C++
loader and to the CLI and requires identical names.

| Code | Meaning |
|------|---------|
| `Ok` | Loaded and valid |
| `SyntaxError` | Malformed notation |
| `UnknownNode`, `UnknownPort` | Edge names a node or port that does not exist |
| `KindMismatch`, `IllegalCycle`, `Duplicate` | Edge or declaration violates the graph rules |
| `InvalidDocument` | Not a valid `.pulpgraph` document (bad JSON, wrong shape) |
| `UnsupportedContract` | Unregistered type or version, or an unsupported contract |
| `ParameterOutOfRange`, `RestoreFailed`, `ResourceLimit` | Value, state restore or size limit refusal |
| `FileUnreadable` | The file is missing or cannot be read |
| `SampleRateMismatch` | Spectral nodes in one `# flow 2` document declare different sample rates |
| `UnsupportedChannelLayout` | A `# flow 2` channel count outside 1 to 16 |

A file over the 64 MiB graph limit is `ResourceLimit` for every subcommand that
loads it (`validate`, `inspect`, `fmt`, `render`, `report` and `diff`).

CLI-only codes (no C++ diagnostic equivalent) cover option handling, probe and
render preconditions, and saving: `missing_option`, `invalid_option`,
`missing_input`, `missing_output`, `unknown_operation`, `invalid_block_frames`,
`graph_file_limit` (a probe graph file over 1 MiB; a missing or unreadable
probe file is `FileUnreadable`), `graph_limit`, `unsupported_node`, `unresolved_node`,
`ambiguous_node`, `prepare_failed`, `render_failed`, `non_finite_output`,
`output_failed`, `invalid_stem_layout`, `output_limit`,
`subgraph_records_unsupported`, and `saved`. In stem mode,
`invalid_stem_layout` exits 2 unless exactly one audio output has 4, 6, ... 16
channels in stereo pairs; `output_limit` exits 2 before rendering when frames
times raw output channels exceeds 57,600,000 samples. The probe adds `invalid_edge_kind`, `unknown_node`
(a probe source or destination name that does not exist; distinct from the
typed `UnknownNode`), `invalid_destination_param`, `event_injection_failed`,
`non_finite_sample` and `unprepared_latency`. Probe attach refusals use the
typed names `Unprepared`, `UnknownPort`, `MissingEdge`, `UnsupportedKind`,
`UnsupportedExecution`, `Busy` and `Detached` (the probe did not attach; `Busy`: a live swap edit is open, or eight
displaced probes are still parked until snapshot holders release them). A test
requires every code the CLI source emits through `fail(...)`, `json_error(...)`,
`code = ...` or the probe refusal table to appear in this list. Save failures use
`GraphSerializer::save_code_name` (`serialization_refused`, `file_too_large`,
`parent_unavailable`, `temporary_unavailable`, `write_failed`, `replace_failed`,
`directory_sync_failed`).

`pulp graph save INPUT --output OUTPUT --json` loads a graph through the same
bounded serializer and writes a canonical copy without modifying the input.
The public `GraphSerializer::to_file` API applies the same 64 MiB file limit and
replaces the destination only after the complete payload is written. JSON save
failures use the typed codes `serialization_refused`, `file_too_large`,
`parent_unavailable`, `temporary_unavailable`, `write_failed`,
`replace_failed`, and `directory_sync_failed`; these names are emitted by the
C++ API and CLI so callers do not need to parse diagnostic text. Save is a
CLI-only write operation; the MCP `pulp_graph` tool remains read-only.

`save`, `fmt` and `canonicalize` keep a saved-identity document's identity
envelope: the input is restored through `GraphSerializer::from_saved_document`
(which refuses a document whose identities or connections do not restore
exactly) and written back with `GraphSerializer::to_saved_file`, so the result
is still a valid `pulp graph diff` input. The written document is always
saved-identity v7 (format 7, a persisted authored ID per node); a v6 input is
written as its deterministic migration, the same IDs
`GraphSerializer::migrate_saved_document` assigns, so rewriting the same v6
file twice gives the same bytes. `save --saved-identity` writes the
envelope for a plain input too, which is how a CLI user produces diff inputs;
its IDs are derived from the input document, so they are deterministic too.
Before it writes, every connection the plain input records must have been
restored; an edge the tolerant loader skipped (a dangling node, an invalid
port) is refused with `InvalidDocument` and a `connection_not_restored` message
(exit 1), and no output is written. A plain `save` without the flag keeps the
tolerant behaviour for edges. Every rewrite refuses an input with a node record
the loader could not add (for example a second Control index input, or a plugin
record without plugin info), with `InvalidDocument` and a `node_not_restored`
message (exit 1), because the written file would silently lose that node.
A document carrying `subgraphs` records is refused with
`subgraph_records_unsupported` (exit 1) and left unchanged, because restoring
those records needs the authoring templates and a plain rewrite would drop every
subgraph instance. For these three subcommands a missing file is
`FileUnreadable` and a file over the 64 MiB limit is `ResourceLimit`.

`pulp graph diff BEFORE AFTER [--json]` compares two saved-identity documents
of the same schema (v7 as written by `GraphSerializer::to_saved_document`, or
two legacy v6 files) by logical node identity, read-only and without loading
plugin code. In v7 the identity is the node's persisted authored ID, so a
renamed node is one changed node and deleting one of two same-named nodes
leaves the other's identity alone. NodeIds are lookup keys only, so two files
that differ only in NodeId numbering compare equal. A v6 file and a v7 file are
refused (`InvalidDocument`, refusal `unsupported_document_profile`); rewrite
the v6 file first. The JSON
result reports `code` (`Ok`), `equal`, a numbering-independent digest of each
compared document (`before_digest`, `after_digest`; equal documents have equal
digests), `nodes`
(`added`, `removed`, and `changed` with each node's differing `fields`; a
spectral node's `spectral` record is compared member by member, as
`spectral.gains`, `spectral.stage`, `spectral.asset` and so on),
`connections` (`added`, `removed`, `changed`, keyed as
`<source identity>[<port>] -> <destination identity>[<port>]`),
`event_connections` (`added`, `removed`, `changed`, the graph event connection
keyed as `<producer identity>[<port>] => <consumer identity>[<port>]`; a kind
change is `changed`),
`spectral_assets` (`added`, `removed`, `changed`, embedded spectral assets by
asset id; new bytes are a new id, so one asset removed and one added),
`layout_changed` (editor layout only, never semantic), and `sections_changed`
(other top-level members such as `format_version` or `sample_regions`; NodeIds
in `sample_regions` are compared as the identities they bind, and the other
sections verbatim). A successful comparison exits 0 whether or not the files
differ. A missing or unreadable file is `FileUnreadable` and a file over the
64 MiB graph limit is `ResourceLimit` (exit 1). A document the saved-document
inspector refuses, including a legacy file without the identity envelope, is
`InvalidDocument` (exit 1) with `refusal` set to the inspector's refusal name
and `side` set to `before` or `after`: a document without the identity envelope
is `logical_identity_missing`, and a pre-v4 legacy file is
`invalid_format_version` (a plain save of a simple graph keeps such an older
format). Both refusals also carry a `hint` naming
`pulp graph save FILE --output FILE --saved-identity`, which writes the
envelope.
Anything other than exactly two files is `missing_input`, and an unknown option
is `invalid_option` (exit 2). The same comparison is the C++
`diff_graph_documents` in `pulp/host/graph_history.hpp`, which also provides the
value-owned `GraphEditHistory` undo/redo over saved documents.

`pulp graph render FILE --input INPUT.wav --output OUTPUT.wav --json` prepares
the saved graph at the input's sample rate and channel count, feeds the decoded
input to its `audio_in` node, and renders the input's length to a float WAV at
the same sample rate. The input must decode to 1-8 channels, 8000-192000 Hz,
1-28800000 frames and at most 57600000 samples in total, with finite samples
(`input_limit` or `non_finite_input`, exit 2). `--frames N` overrides the length
(input shorter than `N` is zero-padded, which renders a tail). A graph with an
`audio_in` node and no `--input` is refused with `missing_input` (exit 2)
rather than rendering silence; a graph without `audio_in` renders 48000 frames
at 48 kHz when no input is given. Unknown or repeated options are refused with
`invalid_option` (exit 2). The JSON result reports `frames`, `sample_rate`,
`channels` (the input channel count, at least 2), `blocks`, and `peak`, the
largest absolute output sample over all channels, so a silent render is visible
without reading the WAV. With `--stems`, one audio output boundary must have 4,
6, ... 16 channels arranged as stereo track pairs, and `--output MIX.wav` is
required. The command stages one float WAV per pair and their stereo sum, then
publishes `MIX.stem-1.wav`, `MIX.stem-2.wav`, and `MIX.wav` without replacing
existing names. This requires a destination filesystem that supports hard
links; a filesystem that refuses them returns `output_failed` (exit 1). JSON
success reports mix `channels: 2`, graph `raw_channels`, ordered `stems`, and
`complete: true`. In stem mode `peak` remains the largest absolute sample of
any raw graph output channel; `mix_peak` separately measures the summed stereo
mix, which can be silent when non-silent stems cancel.

A name that already exists before rendering returns `output_exists` (exit 2)
as a plain error object with `valid: false`, `code` and `message`; no files from
that invocation are published. A late name collision also returns
`output_exists` (exit 2). Its text response names
each path successfully linked before the failure and the failed destination;
JSON returns `valid: false`, `complete: false`, `published_paths`, and
`failed_destination`. Another writer may replace a previously linked path, so
the list records publication attempts, not current ownership. File names alone
do not prove a complete set; use the exit-0 response. The command does not
delete final names after a failure. Unresolved node types, prepare failures and
non-finite output (`non_finite_output`) return exit 1. The MCP `pulp_graph` tool exposes the read-only `inspect`,
`validate`, `explain`, `diff`, `render`, `probe`, `report` and `catalog` operations, and `fmt` forced to
`--notation`, so it prints and never writes; file writing stays in the CLI.

MCP `pulp_graph` operation `diff` takes `before` and `after` (not `path`) and runs the matched
sibling `pulp-cpp graph diff BEFORE AFTER --json`, so its text is the CLI JSON byte for byte. The
process starts without a shell, with a 30-second deadline and a 2 MiB output cap. A comparison that
finds differences exits 0 and is a successful result; `isError: true` means a refusal (CLI exit 1 or
2: `FileUnreadable`, `ResourceLimit`, `InvalidDocument` with `side`, `missing_input`,
`invalid_option`) or a failed or truncated process. The CLI keeps its exit contract (0 for any
completed comparison); there is no diff-style exit code.

`pulp graph report FILE [--sample-rate 48000] [--max-block-size 512]
[--block-size N] [--measure-blocks 16]` prepares the saved graph without loading
plugin code and prints the static realtime report as JSON (schema
`pulp.graph.rt-report`). Each node lists its realtime-safety class and where the
contract came from, whether allocation-freedom is proven, declared or unproven,
its declared worst-case counted work and loop bound, and its artifact and
intentional latency. The graph section reports the compensated total latency,
the number of delayed connections, a measured pass over impulse and silent
blocks, and a `verdict` of `holds`, `does_not_hold` or `unknown` for the block
size, with `reasons`. Unresolved plugin and custom nodes report as unknown.
See [Signal Graph: latency semantics](signal-graph.md#latency-semantics).

`pulp graph probe FILE --input INPUT.wav --source-node source --source-port audio
--destination-node downstream --destination-port audio --block-frames 64 --json`
observes one serial audio edge offline. The JSON report preserves the
public probe identity, sequence, sample-relative timestamps, frame counts,
peak/RMS and loss count. Measurements precede downstream mixing and PDC.
`--edge-kind audio|control|event` selects the probe (default `audio`).
`--edge-kind event` observes a MIDI edge after seeding one fixed note-on.
`--edge-kind control --destination-param ID` replaces `--destination-port` with
an integer parameter id. A control edge ends on a parameter of a registered
Processor node (an application type from the public C++ catalog); the offline
probe admits only built-in input, output, gain and MIDI nodes, none of which
has an automatable parameter, so through the CLI a control request always
refuses with `MissingEdge` and control probes are C++ API only. Each attach
refusal's `message` names the cause and the fix.

`--plan` adds a `plan` object: `nodes` (`id`, `name`, `input_ports`,
`output_ports`) and `connections` (`source_node`, `source_port`,
`destination_node`, `destination_port`, and the booleans `feedback`, `midi`,
`automation`, `audio_rate_modulation`, `sidechain`). `--latency` adds a
`latency_pdc` object: `total_latency_samples`, `nodes` (`node_id`,
`input_latency_samples`, `output_latency_samples`) and `connections`
(`source_node`, `source_port`, `destination_node`, `destination_port`,
`delay_samples`, the compensation delay inserted on that connection). Node and
port values are numeric ids, not names. `--node-loads` adds `node_loads`
(`node_id`, `load`, `callback_count`).
See [edge probe limits and lifecycle](../guides/graph-edge-probes.md).

### SignalGraph notation

`pulp graph catalog --json` projects the default runtime node catalog,
including the spectral constructor rows and the `flow_2_arguments` each takes.
`# flow 2` documents spell audio boundary channel counts and spectral analysis,
identity stage and synthesis identities with an explicit sample rate; mask and
asset payloads stay in saved-graph JSON.
`pulp graph validate FILE.pat --json` uses shared typed strict diagnostics;
`.pulpgraph` validation checks every original connection. `pulp graph fmt
FILE.pat` prints canonical notation, and `pulp graph fmt FILE.pulpgraph
--notation` converts supported saved graphs without discarding unsupported
state. `pulp graph save FILE.pat --output FILE.pulpgraph` persists the graph.
Application Processor registrations use the public C++ catalog. See
[notation profile and limitations](../guides/graph-patch-notation.md).

### Sample-region graph inspection

Sample-region graph and capability reports are read-only views of the declared
Processor contract. Use the inspector/capability output to see region IDs,
promoted parameters, causality, and proof disposition; execution still requires
canonical graph admission. The installed `sample-region-allpass-consumer` is the
validation path for signed bake/load and scalar-oracle output.

### inspect

**Status**: experimental

Static metadata and offline artifact audit for Development Inspector. The
command reads a product path and emits a report. It has no live session route.

```bash
pulp control profiles --json
pulp inspect audit path/to/MyProduct --json
```

| Command | Result |
|---|---|
| `profiles` | Deprecated alias for `pulp control profiles`; removed in Pulp 0.800.0 on 2026-10-01. |
| `audit ARTIFACT` | Read-only artifact check for the canonical manifest, profile/digest markers, declared capabilities, and known external surfaces. The artifact is never loaded. |

The only option is `--json`. There are no `list`, `capabilities`, `doctor`,
generic method, mutation, screenshot, host, port, or publication-selector
routes.

`audit` ships even when `PULP_ENABLE_INSPECTOR=OFF`, never connects to a
session, and exits 0 for pass, 1 for block, and 2 for invalid invocation. JSON
uses `pulp.control.audit.v1`. Artifact and manifest symlinks are rejected,
sidecars are capped at 1 MiB, and direct-file and directory modes apply the same
safe-identity rules.

This is an intentional temporary capability reduction, not a claim that live
inspection is complete. Phases 4–7 retain the replacement roadmap: finish the
trusted launcher and host adapters, route typed live operations through the
canonical broker/control platform, migrate supported clients, and close the
shipping/negative-control evidence. No phase may restore a legacy Inspector
fallback.

### control

**Status**: experimental

`pulp control` is the canonical installed adapter for the owner-local capability
broker. It authenticates the broker against the installed signed
`pulp-control-broker`, authenticates each signed CLI connection, associates it
with a broker-owned reconnectable installed-client ID, and selects live targets
only by exact broker-issued `instance_id`. There are no
host, port, discovery-file, newest-instance, label-selection, or raw protocol
flags.

```bash
pulp control profiles --json
pulp control capabilities
pulp control capabilities --json
pulp control instances --json
pulp control status --instance <id> --explain
pulp control grant-request --instance <id> --profile inspect-readonly --json
pulp control grant-request --instance <id> \
  --operation dev.pulp.runtime/evaluate@1 --json
pulp control call --instance <id> dev.pulp.state/read@1 --params '{}'
pulp control call --instance <id> dev.pulp.render/offline@1 \
  --params '{"input_artifact_id":"<id>","max_frames":48000,"timeout_ms":5000}' \
  --timeout-ms 10000
pulp control artifact --id <artifact-id> --out result.wav --json
pulp control revoke --grant <grant-id>
pulp control audit path/to/MyProduct --json
```

`profiles` reads the shared declared `off`, `observe`, and `develop` registry
without connecting to the broker. `pulp inspect profiles` is its deprecated
compatibility alias and will be removed in Pulp 0.800.0 on 2026-10-01.

`capabilities` answers "what can be called, and what gates it" without a broker
connection or a live instance. Human output lists every capability with its
risk, executor, evidence kind, grantability, profile membership, and the typed
operations it gates. `--json` emits the canonical
`dev.pulp.control/registry@1` projection, which carries both JSON Schema
bodies and their digests, so an offline caller can build a request before any
instance exists. The registry is an upper bound on the callable surface, never
a grant: an operation still needs a live instance and an effective grant.

`instances` starts the broker-owned `ordinary-standalone` installed host when
the live inventory is empty, waits within the command's bounded management
budget for its exact registration, and then lists the inventory. It never
accepts an executable path or launch arguments from the caller. Repeated calls
only read inventory while an instance is already live.

`status --explain` reports the exact live registration but does not execute an
operation. Consequently `implemented`, `built`, `host_available`, `activated`,
and `session_live` are `not_evaluated`; operation-specific policy and grant
terms are evaluated only by the corresponding call or watch request.

`grant-request` requires exactly one selector: `--profile PROFILE` for a
declared capability set, or `--operation OPERATION` for one grantable typed
registry operation. The operation form is how callers request critical
operations such as `dev.pulp.runtime/evaluate@1`, which intentionally belongs
to no reusable profile. Unknown, non-grantable, and arbitrary operation IDs are
rejected. The command never mints authority in the CLI. A trusted broker consent
source must approve it; otherwise the stable result is `consent-required`.
The broker derives a reconnectable client principal only after each invocation
passes kernel peer observation and installed-code identity policy. Grants remain
usable by later CLI invocations for their bounded lifetime and can therefore be
revoked by a later `pulp control revoke`; a broker restart intentionally drops
that in-memory authority.

`call` and `watch` request a connection-bound grant when `--grant` is omitted,
so consent and invocation share one authenticated process session. Without
`--profile`, that implicit grant is scoped to the exact typed operation; this
keeps operations outside reusable profiles reachable without broadening the
grant. An explicit `--profile` remains available when the caller intentionally
needs that declared capability set. They validate `--params` against the
operation registry before dispatch and print the broker receipt. `--timeout-ms`
is one end-to-end deadline for broker connection,
client enrollment, instance lookup, grant issuance, negotiation, and the final
request (1–300000 ms, default 3000); each stage receives only the time remaining.
Use a value longer than the operation's own schema-level timeout for offline work.
`artifact` reauthorizes every chunk against original
receipt/grant lineage. Human output and `--json` describe the same result;
usage errors exit 2 and broker/policy/operation failures exit 1. A failed operation prints
why. An operation the instance does not declare is refused as `capability-unavailable`
before a grant is requested, whatever `--profile` or `--grant` says. With an SDK whose UI
comes from Vellum, a refusal of one of the
[operations that UI does not serve yet](capability-control.md#operations-a-vellum-ui-does-not-serve-yet)
also names the tracking issue and what to use instead.

### trace

**Status**: experimental

The live trace lifecycle is experimental. `start` and `stop` use the canonical
capability-control client: broker authentication, trusted-host enrollment,
consent, grants, and receipts determine the target and authority. `start` and
`stop` optionally accept `--instance ID` for exact broker-owned selection;
omitting it preserves fail-closed unambiguous selection. Rust exposes no
alternate discovery, publication-selection, or raw host/port path.
Production remains default-denied when no authorized control session can be
opened. Offline
`query --trace`, the three named GPU questions, `fetch`, `doctor`, and `open`
are wholly offline.

```bash
pulp trace start --instance INSTANCE_ID --categories dsp,render --ring-mb 128
pulp trace stop --instance INSTANCE_ID               # → prints the .pftrace path
pulp trace query "SELECT name, dur FROM slice ORDER BY dur DESC LIMIT 20" --trace /tmp/x.pftrace
pulp trace gpu-startup --trace /tmp/x.pftrace --json  # ranked, unverified until A3 budget
pulp trace gpu-health --trace /tmp/x.pftrace --json   # pass/fail/unavailable
pulp trace gpu-probe --trace /tmp/x.pftrace --json    # bounded evidence correlation
pulp trace doctor                                 # offline trace_processor readiness
pulp trace fetch                                  # download the pinned trace_processor (zero-install offline query)
pulp trace open /tmp/x.pftrace                    # serve on loopback + open in the Perfetto UI
```

Options:

- `--instance ID` on `start` and `stop` selects one exact broker-owned live
  instance. Legacy `--port`, `--session`, and `--publication` selectors remain
  removed; offline trace verbs reject `--instance`.
- `--json` - emit machine-readable output; live start/stop return the canonical
  control response

Subcommands:

| Subcommand | Inspector method | Description |
|------------|------------------|-------------|
| `start [--instance ID] [--categories LIST] [--ring-mb 1..512]` | canonical `dev.pulp.trace/session-control@1` | Begin a broker-authorized session recording selected span categories into a bounded in-process ring. The host owns the flushed trace destination. |
| `stop [--instance ID]` | canonical `dev.pulp.trace/session-control@1` | Flush the broker-authorized session and print the `.pftrace` path. |
| `query "<sql>" --trace FILE.pftrace` | `trace_processor` (offline) | Run SQL against a flushed `.pftrace` via `trace_processor_shell` (`$PULP_TRACE_PROCESSOR` → pinned Pulp-fetched build → `$PATH`; see `pulp trace fetch` / `doctor`). Returns trace_processor's native table; `--format table` is the only explicit format. |
| `gpu-startup --trace FILE.pftrace` | checked-in `pulp_gpu_startup_breakdown` view | Rank proven cold/setup separately from steady-state contributors; unanchored work remains unknown. Complete scheduler coverage distinguishes CPU-running from non-running wall time; the verdict remains `unverified` until A3 defines a measured budget. |
| `gpu-health --trace FILE.pftrace` | checked-in `pulp_gpu_health_transitions` view | Return typed pass/fail health and device-loss evidence. |
| `gpu-probe --trace FILE.pftrace` | checked-in `pulp_gpu_probe_correlation` view | Correlate bounded probe/readback evidence and return typed pass/fail. |
| `doctor` | client-side | Report offline `trace_processor` readiness. |
| `fetch` | client-side | Download + SHA-256-verify the pinned `trace_processor_shell` (Perfetto v57.2) into `$PULP_HOME` so offline `query --trace` works zero-install. Idempotent (no-op when present). `--json` emits `{version, platform, path, already_present}`. |
| `open <file.pftrace> [--no-browser] [--keep-alive-seconds N]` | client-side | Serve the trace from a loopback-only HTTP server and open it in the Perfetto UI via `?url=` (browsers block `file://`). `--no-browser` prints the URLs to paste; `--keep-alive-seconds` bounds how long the server waits for the UI to fetch. `--json` emits `{trace_path, serve_url, perfetto_url, browser_opened, served}`. |

Named GPU analysis emits `pulp.trace-gpu-analysis.v1`: a verdict, capture
completeness, ranked contributors, evidence IDs, concrete next actions,
and a Perfetto UI open command/search terms. Startup exposes separate
`cold_start_contributors` and `steady_state_contributors`; contributor CPU and
non-running durations/classification appear only when scheduler `thread_state`
intervals cover the complete contributor; partial coverage remains unavailable.
Unindexed spans without a first-frame temporal anchor use phase `unknown`.
`capture_integrity` records
whole-trace slice, unfinished-slice, data-loss, and no-flush counts.
`observed_categories` is derived independently from the parsed trace, never
supplied by a scenario adapter. `category_scope` binds those categories to the
single evidence ID and stable Perfetto process instance (`process_upid` plus
OS PID) selected by the named question; categories from another process or
evidence cohort cannot satisfy an acceptance requirement.

`gpu-startup` is the one question that answers a capture recorded without GPU
evidence instrumentation. When no span anywhere in the trace carries a
`debug.gpu_evidence_id`, it admits a single untagged cohort and reports
`evidence_ids: []` with `category_scope: null` — there is no ID to scope
categories by, so `observed_categories` is empty as well, and the breakdown is a
ranking claim rather than a correlation claim. That relaxation is all-or-nothing:
one evidence ID anywhere in the capture — including on a `gpu_probe*`,
`gpu_readback*` or `gpu_health_transition` span, none of which are startup
candidates — drops the untagged cohort and restores the exact
shared-evidence-ID requirement. An untagged capture holding more than one
frame-zero anchor, or spanning more than one process, also fails closed, because
untagged rows carry no ID to separate one startup lifecycle from the next.
`gpu-health` and `gpu-probe` never relax; an untagged capture is `unavailable`
there.

Probe diagnostics
`cpu_oracle_mismatch` and `magnitude_dispatch_failed` are closed causal
failures even if an inconsistent producer also labels adapter health healthy.
Every tooling-owned `gpu_probe*`/`gpu_readback*` candidate must carry an
evidence ID; an untagged tooling candidate invalidates the cohort while generic
untagged backend spans remain allowed. When `gpu-health` or `gpu-probe` answers
nothing, the reported reason separates the two causes: a capture holding the
question's spans that cannot correlate them returns
`invalid-evidence-correlation`, and only a capture holding none of that work
returns `missing-question-category`.
Empty/never-flushed files, processor-reported truncation, positive data-loss/no-flush stats, missing
categories, unfinished slices, and invalid probe correlation return
`unavailable` with exit 2; they do not silently pass. Long acquire/present wall
time without scheduler evidence is not labeled blocking. `gpu-health` and
`gpu-probe` use exit 0/1 for pass/fail.

The span category taxonomy is `dsp`, `dsp.node`, `render`, `layout`, `canvas`,
`text`, `js`, `gpu`, `state`, `io`. Tracing is a dev-only tool: never ship a
plugin with `PULP_TRACING` enabled.

### tweaks

**Status**: experimental

Inspect the `pulp-tweaks.json` sidecar the inspector overlay writes for
direct-manipulation edits. Tweaks are keyed by `stable_anchor_id`; after a
design re-import an anchor may no longer exist in the live tree, so the
tweak silently stops applying. `pulp tweaks diff` surfaces this — it is the
CLI mirror of the inspector's drift drawer, sharing the same drift-detection
logic underneath.

```bash
pulp tweaks diff
pulp tweaks diff --tweaks pulp-tweaks.json --design design.json
pulp tweaks diff --design design.json --json
```

`tweaks diff` classifies every stored tweak against a design snapshot:

- **clean** - the anchor (and property) still resolve
- **drifted** - the anchor survives but the targeted property is gone
- **orphaned** - the anchor itself is gone (re-import removed the element)

The design snapshot comes from `--design FILE`, a small JSON "anchors
manifest" in any of three shapes:

```json
["anchor-a", "anchor-b"]
```

```json
{ "anchors": ["anchor-a", "anchor-b"] }
```

```json
{ "anchors": { "anchor-a": ["paint.color", "layout.padding"] } }
```

The first two forms enable anchor-only matching (orphan detection); the
third (anchor → property-path map) additionally enables property-level
drift detection. With `--design` omitted, the snapshot is empty and every
tweak is reported as orphaned.

Options:

- `--tweaks FILE` - path to `pulp-tweaks.json` (default: auto-resolved project sidecar)
- `--design FILE` - anchors-manifest JSON to diff against (default: empty)
- `--json` - emit the drift report as JSON instead of human-readable text

Exit code: `0` when no drift, `1` when drift is found, `2` on a usage or
file error.

### import-design

**Status**: partial

Import designs from local Figma `.fig` files, Figma REST/file JSON, the Pulp
Figma plugin, Stitch, v0, Pencil, Claude Design, generic runnable HTML, React
JSX, or Google DESIGN.md source files into generated Pulp UI code. Runnable
HTML auto-detects its source, so `--from` is optional for that lane.

Pass `--project` to import into a Vellum project using `vellum import` options.
Both `--project ./editor` and `--project=./editor` select that route even
when the legacy helper is installed. The bundled CLI can import directly
from the unpacked SDK. It checks the importer against the pinned archive
and requires a matching project version. A verified project also needs the
same artifact, platform and source commit. Local development projects keep
their unverified identity. A missing importer or a mismatched pin stops the
command before it changes the design. Use `PULP_VELLUM_CLI` to select a
separate Vellum installation.

For browser HTML, Vellum detects the Claude Design fingerprint. With a
Vellum CLI that supports `--fail-on-unbound-interactions`, the flag requires
authored gestures to have resolved native bindings before writing the import.

```bash
pulp import-design --project ./editor --source-type html \
  --interaction-plan ./interaction-plan.json \
  --fail-on-unbound-interactions ./Instrument.dc.html
```

Without `--project`, a Pulp build that omits the `pulp-import-design` binary
exits 2 and prints the equivalent `vellum import` spelling, for
example `vellum import pencil ui.json`, or says that Vellum has no route yet
for the source. Vellum imports into a Vellum project and writes canonical
DesignIR rather than `ui.js`. A baked emit translates in full
(`--from figma --file d.json --mode baked --emit cpp --output ui.cpp` becomes
`vellum import --source-type figma d.json --mode baked --emit cpp --out ui.cpp`).
An argument Vellum cannot express, such as `--output` on a project import or
`--tokens`, is named instead of being dropped from the spelling.

```bash
pulp import-design --from fig --file design.fig --outline
pulp import-design --from fig --file design.fig --frame 'Plugin UI' --output ui.js
pulp import-design --from figma --file frame.json
pulp import-design --from figma-plugin --file scene.pulp.json --frame 'Plugin UI'
pulp import-design --from figma-plugin --file design.pulp.zip
pulp import-design --from stitch --file screen.html --screen 'Main'
pulp import-design --from v0 --url 'https://v0.dev/t/abc123' --output ui.js
pulp import-design --from pencil --file ui.json --output ui.js --tokens tokens.json
pulp import-design --from v0 --file card.tsx --dry-run
pulp import-design --from claude --file design.html --classnames classnames.json
pulp import-design --file design.html --output ui.js
pulp import-design --file design.html --fit-authored-frame --output ui.js
pulp import-design --from designmd --file DESIGN.md --tokens out.json
pulp import-design --from jsx --file bundle.js --mode live --emit js --output live-ui.js
pulp import-design --from jsx --file bundle.js --mode baked --emit cpp --output imported_ui.cpp
```

Accepted `--from` values: `fig`, `figma`, `figma-plugin`, `stitch`, `v0`,
`pencil`, `claude`, `html`, `designmd`, `jsx`.

Supports `--url` (fetched through an argv-safe `curl` invocation into a unique temporary file), `--frame` (Figma frame selection; required guid or name for `--from fig` unless using `--outline`), `--outline` / `--page` for local `.fig` files, and `--screen` (Stitch screen selection). See [Design Import API Reference](design-import.md) for the full flag list.

A successful JS-lane import (including `--dry-run`) ends with a one-line
per-stage timing breakdown on stdout:

```
✓ imported "A Channel FX" (1264 nodes) in 4.47s  — decode 157ms · parse 178ms · codegen 3.93s · render 177ms
```

`decode` covers everything that produces the parseable envelope content (for
`--from fig` that includes the offline Node decode subprocess); `render`
appears whenever validation rendered. Runnable browser-backed HTML validates
automatically; other lanes require `--validate`. Durations print as `123ms`
below one second and `4.47s` at or above it; the total is measured to the
moment of printing, so it also absorbs writes and reports.

For `--from claude`, the CLI emits a `classnames.json` artifact alongside the generated JS view and `tokens.json`. The artifact maps `classname → { cssProp(camelCase): cssValue, ... }` for every `<style>` rule with a plain classname selector — `@pulp/css-adapt` (and downstream) consumes it to merge class-based styles into inline before forwarding to bridge calls. Mirrors the output shape of Spectr's `tools/extract-html-bundle/extract.mjs`.

For `--from designmd`, the CLI emits **only** a `tokens.json` (W3C
DTCG) — no `ui.js`, because DESIGN.md describes a design system, not
a screen. See [Import: DESIGN.md](imports/designmd.md) for the full
contract (supported subset, reference resolution, detection rules,
exit codes, diagnostics, and current limitations).

| Flag | Description |
|------|-------------|
| `--output <path>` | Destination for the primary generated artifact. The built-in default primary artifact is live JS at `ui.js`; sidecars remain anchored beside this path when not explicitly overridden. |
| `--emit {js\|ir-json\|cpp\|swiftui}` | Select the primary artifact kind. `js`, `ir-json`, `cpp`, and `swiftui` are implemented; `cpp` and `swiftui` require `--mode baked`. `swiftui` emits a baked native SwiftUI view (`ImportedPulpView.swift` + a per-view `<RootView>Theme.swift` + binding manifest). Built-in default: `js`; persistent default: `import_design.default_emit`. |
| `--mode {live\|baked}` | Select the import runtime model. Built-in default: `live`; persistent default: `import_design.default_mode`. `baked` emits canonical IR or baked C++ via `--emit ir-json\|cpp`. |
| `--snapshot-semantics {fail\|warn\|accept}` | JSX baked snapshot policy. `fail` rejects dynamic APIs by default, `warn` proceeds with diagnostics, and `accept` proceeds silently. |
| `--allow-network-fetch` | Allow DesignIR asset-manifest HTTP(S) fetches at import time. |
| `--browser <path>` | Explicit Chromium/Chrome executable for browser-solved HTML import; overrides `PULP_DESIGN_BROWSER`, browser mode, managed Chrome for Testing, and system discovery. |
| `--fit-authored-frame` | For standard runnable browser-backed HTML imports, derive a bounded viewport from the first occupying body child, reload the same Chromium target once, and accept only a contained authored-frame fixed point. This explicit opt-in cannot be combined with an explicit `--render-size`, `--browser-interactions`, `--offline`, token export, or detect/report modes; non-browser input is rejected. |
| `--browser-interactions <json>` | Apply a `pulp-browser-interactions-v1` click/context-click/type/wait plan before browser evidence capture. Without it, capture remains on the settled initial state. |
| `--offline` | Explicitly use the lower-fidelity static HTML parser instead of Chromium. |
| `--allow-browser-network` | Permit only public HTTPS origins declared by the source document during browser evaluation; local/private destinations remain blocked and fetched content is recorded in capture provenance. |
| `--asset-cache <path>` | Asset cache directory for HTTP(S) imports. Defaults to `PULP_IMPORT_ASSET_CACHE` or the user cache. |
| `--asset-root <dir>` | Also allow local assets under `<dir>` (relative to the working directory; symlinks are resolved, so a link cannot leave it). May be repeated. By default an import reads and copies local assets only from the design's own folder and the asset cache, and refuses any other path. |
| `--asset-timeout-ms <ms>` | Per-request network asset timeout. |
| `--asset-hash <uri=sha256>` | Expected content hash for an asset URI; may be repeated. |
| `--classnames <path>` | Where to write the classname artifact (default: `classnames.json`). Only emitted for `--from claude`. |
| `--emit classnames` | Force-emit `classnames.json` (default on for `--from claude`). |
| `--no-emit-classnames` | Skip the classname artifact for the run. |
| `--tokens <path>` | Output token file (default: `tokens.json`; `theme.css` for `--format css-variables`). |
| `--emit-w3c-tokens <path>` | Additionally write the imported tokens as a W3C Design Tokens (DTCG) document (`-` = stdout). `/` in token names nests into DTCG groups, dimensions use the `{"value": N, "unit": "px"}` object form, and variable provenance (id/collection/mode/adapter) lands under `$extensions["dev.pulp.source"]`. String tokens whose names clearly denote a font family (segments like `fontFamily`/`typeface`/`font`, split on `/` or `.`) emit as `$type: "fontFamily"` (comma-separated stacks become the DTCG array form); all other strings are parked losslessly under the document-root `$extensions["dev.pulp.nonStandardTokens"]` with their provenance, so every emitted token carries a standard DTCG `$type`. Additive — no other output changes. |
| `--validate` | Render generated JS and validate layout. Browser-backed HTML always runs its required browser-to-DesignIR A/B validation; this flag additionally publishes convenience render/diff files beside the primary output. |
| `--screenshot-backend {skia\|coregraphics}` | Validation render backend; browser-backed HTML uses it for the automatic A/B gate. `skia` (default) composites file-backed images; `coregraphics` draws an image's filename placeholder, so it is not faithful for asset-rich designs. |
| `--knob-style {silver\|sprite\|auto\|standard\|default}` | Knob rendering mode. The default is the native silver/vector path; `sprite` opts into PNG sprite skinning. |
| `--fader-style {skin\|skinned\|default\|plain}` | Fader rendering mode. The default is derived skinning; `default` and `plain` opt out to the unskinned native look. |
| `--meter-style {skin\|skinned\|default\|plain}` | Meter rendering mode. The default is derived skinning; `default` and `plain` opt out to the unskinned native look. |
| `--format {w3c\|css-variables\|tailwind\|json-tailwind\|css-tailwind}` | Token export format. `w3c` (DTCG JSON) is the default; `css-variables` emits CSS custom properties (`.dark` modes → `@media (prefers-color-scheme: dark)`); the `tailwind` variants require `--from designmd`. Unknown values exit 2. |

`--fit-authored-frame` is intentionally fail-closed. After the single reload,
the authored root must resolve to the same bounded frame and be fully contained;
otherwise import refuses with a stable authored-frame diagnostic instead of
accepting ambiguous pixels. Rerun without the flag to use the existing viewport
workflow. The `import-design` command is not an MCP surface: agents use this
same `pulp import-design ...` CLI route directly.

With `--emit ir-json`, relative asset references from a `--url` import resolve
against the source URL. The manifest keeps the authored relative URI and also
records the resolved `source_url` used for HTTP(S) fetching.

The shipped default remains live runtime import: `--mode live --emit js`.
Persist different defaults with:

```bash
pulp config set import_design.default_mode baked
pulp config set import_design.default_emit ir-json
```

Set `import_design.default_emit cpp` for baked C++ by default. If only
`import_design.default_mode baked` is set, `ir-json` is implied. For temporary
session overrides, use `PULP_IMPORT_DESIGN_DEFAULT_MODE` and
`PULP_IMPORT_DESIGN_DEFAULT_EMIT`; direct CLI flags override the matching
config and environment value. `pulp status` shows the effective defaults.

Browser selection is `--browser` > `PULP_DESIGN_BROWSER` >
`PULP_DESIGN_BROWSER_MODE` / `import_design.browser` > an explicitly installed
managed Chrome for Testing > system Chrome/Chromium. The default is `auto`;
imports never download a browser. Use `pulp tool install
chrome-for-testing`, `pulp tool doctor chrome-for-testing --run`, and `pulp
tool uninstall chrome-for-testing` for the opt-in managed lifecycle.

With `--from jsx --mode live --emit js`, the CLI writes the precompiled JSX
runtime bundle verbatim for runtime import. That pass-through path rejects
`--validate`, `--reference`, `--diff`, and `--debug` because it does not parse or
render the bundle. With `--from jsx --mode baked --emit ir-json|cpp`, the CLI
captures a runtime snapshot into DesignIR and records snapshot provenance. DOM
bundles are captured through the DOM walker; live/native bundles that render
through `@pulp/react` are frozen from the native `WidgetBridge` tree and record
`runtime_native_snapshot` plus `snapshotSource: native-view`.
Dynamic APIs such as `setInterval`, `setTimeout`, `requestAnimationFrame`,
`Date.now`, `new Date`, `performance.now`, `Math.random`, and `fetch` fail by
default under `--snapshot-semantics fail`; comments and string literals are
ignored. Use `warn` to continue with a structured diagnostic, or `accept` to
continue without that diagnostic.

### export-tokens

**Status**: experimental

Export a theme as W3C Design Tokens JSON.

```bash
pulp export-tokens --file theme.json --tokens tokens.json
pulp export-tokens --dry-run
```

In a build whose UI comes from Vellum, this command runs `vellum design export-tokens` with the
same options.

### seq

**Status**: experimental

Inspect and edit canonical timeline project JSON through the same registry,
decoder, immutable model, and `DocumentSession` transaction path used by the
engine.

```bash
pulp seq schema
pulp seq validate song.pulpseq.json
pulp seq explain song.pulpseq.json [--sample-rate 48000]
pulp seq apply song.pulpseq.json commands.json [--out changed.pulpseq.json] \
  [--writer-profile proposal|editor|trusted]
pulp seq capabilities [--writer-profile proposal|editor|trusted]
pulp seq export song.pulpseq.json --format smf --plan
pulp seq export song.pulpseq.json --format smf --out song-smf \
  [--accept-loss concept-id]...
pulp seq export song.pulpseq.json --format dawproject --out song.dawproject \
  [--accept-loss concept-id]...
pulp seq import song.mid --format smf --out imported-song
pulp seq import song.dawproject --format dawproject --out imported-song
pulp seq view outline song.pulpseq.json
pulp seq view region song.pulpseq.json --sequence 2 --start 0 --end 1920 \
  [--limit 100] [--absolute] [--after <token>]
pulp seq view diff song.pulpseq.json commands.json \
  [--writer-profile proposal|editor|trusted]
```

`validate` compiles the project and reports every compile refusal in a
`diagnostics` array, exiting non-zero when it emits one. Compiling is the
validation: a document can satisfy the schema and still describe something the
compiler will not lower, so a validator that only decodes accepts work that
cannot be played. Each diagnostic names its refusal with the stable `code`
enumerator name and names the `item` it refused, as a quoted decimal id or
`null` where the refusal names no single item. The numeric `code_id` beside it
is a debugging aid and carries no contract, because the refusal vocabulary is
appended to. A project that cannot be opened at all is a failure to read rather
than a refusal, so it reports its `stage` instead of an empty diagnostic list.
The `pulp_timeline_validate` MCP tool returns the same payload and marks the
result an error, so the CLI and MCP answers are identical by construction.

`apply` accepts an array of typed command envelopes. It prints the committed
project and revision as JSON; `--out` also writes the canonical project member
through a sibling temporary file. Invalid projects, unknown command types,
precondition conflicts, and empty command batches fail without publishing a
partial edit.

`--writer-profile` selects the authority the edit is admitted under. `proposal`
admits every command class but no removal and carries a small retained-byte
quota; `editor` (the CLI default) admits every class and intent under a finite
quota; `trusted` admits everything with no quota. An unrecognized name is a
usage error rather than a fallback to a wider authority. A refused edit prints a
typed refusal naming the conflict, the offending command, and — when the
authority itself was denied — the class and intent it required, by name.

`capabilities` reports what each named profile admits, as class and intent
names. It never emits a bit index or a raw capability integer, so a caller
cannot come to depend on the internal encoding.

With no `--writer-profile`, the same object also carries a `device_catalog`:
every built-in device a track's device chain may name, plus the two bounds
admission enforces on a chain. Each device entry carries the `binding_key` a
placement must name, a `domain` of `event-to-event` or `event-to-audio` (an
event-to-event device may precede an event-to-audio one, never follow it), and
the `latency_samples` the device reports — so a caller can add the chain's
latencies and predict both the scheduling-window shift and a refusal past
`latency_ceiling_samples` without authoring anything. `max_chain_length` is the
longest chain the host binding lowers; a longer one is refused rather than
truncated. A device's `parameters` list publishes each stable ID, plain value
range, default, unit, and behavior flags. The built-in humaniser's Timing Depth
and Velocity Depth are direct runtime controls: both are non-automatable,
non-rampable, non-modulatable, and are not persisted in Timeline placement
state. The `pulp_timeline_device_catalog` MCP tool returns the same object from
the same encoder, so the CLI and MCP answers are identical by construction.

`export` first plans conversion against the selected format and stops unless
every reported lossy concept has its own repeated `--accept-loss <concept-id>`
argument. There is deliberately no force or accept-all switch: a newly
introduced loss stops an unattended pipeline until that exact concept is
reviewed. Unknown concept IDs are rejected. `--plan` rejects `--out` and
`--accept-loss`, always writes nothing, and returns the canonical manifest plus
`required_consent`, including for a lossless project that could otherwise
export immediately. Publishing requires `--out`. Normal refusal and successful
export results carry the same manifest object.

Import publishes only to a new directory. SMF export likewise publishes a new
artifact directory containing `project.mid` and the canonical interchange
manifest. DAWproject export instead publishes one standard `.dawproject` ZIP
containing root `project.xml`, the manifest, and referenced media entries (for
example under `audio/`). Every destination, including a symlink, must not
already exist. Staging is private and publication is atomic and no-replace.

SMF import accepts a MIDI file. DAWproject import accepts a `.dawproject` ZIP,
requires a bounded root `project.xml`, rejects unsafe, duplicate, encrypted, or
symlink entries, and resolves media only from safe package-relative entries.
Both imports create `project.json` in the new destination plus sealed media
where the imported document references it.

`explain` reports the compiled track plan, including clip IDs, note-event and
audio-region counts, and automation presence. Plugin latency is a host-binding
property, so the headless report returns `pdc_offset_samples: null` rather than
claiming a value it cannot measure.

Each track also reports a `production_mode` (`synchronous` or `buffered` — where
its content is produced relative to the audio callback) and a `reproducibility`
class (`deterministic`, `tolerance`, `materialized`, or `best_effort` — what a
second render of the same document may claim about the first). The top-level
`reproducibility` is the weakest claim any track makes, so a caller reading only
that field never over-reads a render as bit-reproducible. Every content path the
compiler lowers today is produced in band, so tracks report `synchronous`.

`view` projects the same document as a bounded, versioned agent view and never
writes to it. Every payload carries a `version` field, so a consumer pins the
projection shape rather than inferring it. The same encoders back the
`pulp_timeline_view_outline`, `pulp_timeline_view_region`, and
`pulp_timeline_view_diff` MCP tools, so the CLI and MCP payloads are identical
by construction rather than by review. `pulp_timeline_device_catalog` is the
fourth read projection over the same model, answering what a device chain may
name; `pulp seq capabilities` emits it from the same encoder.

`view outline` returns the project, sequence, track, and clip identities with
per-node content hashes and an explicit count of what the view omitted.
`view region` pages one half-open window of clips from a single sequence; the
window is read in the musical timebase unless `--absolute` selects the absolute
one, and a page that has more to give returns a `next` continuation token to
pass back verbatim as `--after`. `view diff` applies the supplied commands to an
in-memory copy and reports which items changed and how, leaving the project on
disk byte-for-byte as it found it. Because that copy is a real transaction, the
diff carries the same authority `apply` does: `--writer-profile proposal` is
refused a removal by name rather than reporting a change it would not admit.

See [One typed edit through CLI and MCP](../guides/timeline-sdk.md#one-typed-edit-through-cli-and-mcp)
for a generated-schema lookup, complete command envelope, transactional apply,
validation, explanation, render, import/export interchange, and the equivalent
ten-tool MCP flow.

### render

**Status**: experimental

Render the root arrangement of a canonical timeline project to a Float32 WAV
without opening an audio device.

```bash
pulp render song.pulpseq.json --out song.wav [--sample-rate 48000] [--tail-frames 24000]
```

`--tail-frames` renders that many extra frames after the sequence ends, so a
delay, reverb, or release envelope still ringing past the last event is captured
rather than cut at it. It defaults to `0`, which ends the file exactly at the
sequence end — the length an unflagged render has always produced. The tail is
counted against the same in-memory render budget as the sequence itself, and a
tail that overruns that budget is refused rather than truncated. The emitted
JSON reports the requested tail alongside the frames actually written.

The renderer resolves local asset locators, compiles the immutable playback
program, and processes it in bounded blocks. It currently renders arrangement
audio only; MIDI instruments, hosted device chains, and their latency
compensation require a host binding and are not silently simulated. Use
`pulp audio compare` afterward for advisory before/after quality analysis.

### audio

**Status**: experimental

Before `audio render` or `audio validate` measures anything, the installed
launcher or MCP server checks the selected `pulp-cpp` release. If the versions
differ, exit 2 means the command could not measure. The `--json` and MCP
responses set `available` to false. The reason names both executables, their
versions and the next command. Restart an open MCP session and check the
installed launcher with `pulp doctor --versions --json`. An old server can
remain in memory after a successful upgrade. Follow the launcher's repair
instructions only if it still reports a mismatch. When updates are disabled,
restore the matching binaries from one package. In a source tree, rebuild
the `pulp-cli` target. A project SDK pin does not change a WAV measurement.

On `probe-timeout`, retry when the machine is less busy. The ten-second
limit applies to the version check. The launcher lets the render finish.
`pulp --version` and `pulp -V` print the launcher's version without
starting the engine, even with `PULP_USE_CPP=1`. Use `pulp version` without
that override for a diagnostic warning.

If a Pulp source checkout declares a different version and has its own built launcher, Pulp hands the command to that launcher first.

This listing starts no measurement engine. Both `pulp audio validate list` and MCP `operation=list`
report `available` when the engine file is in place and always set
`release_checked` to false. The measurement checks the release. The engine is
the `pulp-cpp` beside the launcher or MCP server. The launcher named `pulp` is
not an engine, and a `pulp-cpp` that is only on `PATH` is not used.

In a Pulp checkout MCP uses the checkout's own build. Any other project uses a
`pulp-cpp` in its `build` folder, or else the installed one. `PULP_BUILD_DIR`
names one build folder for MCP. If the engine is not there, the listing says so
and a measurement exits 2.

To test a different release deliberately, select a checkout build or set
`PULP_RS_CPP_BINARY` to the engine path for the Rust launcher. Keep the returned
`release_pair` with the result. It names the launcher and engine that produced
it. The override still needs a readable `pulp-cpp version`. Explicit overrides
and external MCP checkout engines carry this identity even when versions
match. A launcher or server that automatically selects its own matching
build forwards the native report unchanged.

If an alternate engine returns an incomplete or contradictory validation
report, `companion-report-unavailable` means the result cannot be trusted.
Check the selected engine's JSON against its process exit code. A pass (0)
or measured failure (1) has `available: true`. An unavailable reading (2)
has `available: false` and a reason. A WAV summary has no verdict.

Repo-level audio analysis tooling. Manages offline audio model metadata, reads reproducible excerpt bundles, and runs live/offline Audio Scope analysis. The current `excerpt-find` path is a WAV-first deterministic/null-backend ranking scaffold for dataset and evaluation workflows; it does not run semantic text/audio embedding inference yet. This is developer tooling for building datasets and evaluation corpora — not a runtime API.

```bash
pulp audio                                      # Show help
pulp audio model list [--json]                  # List registered models
pulp audio model status [--json]                # Show configured + resolved model
pulp audio model activate <model-id> [--json]   # Activate an installed model
pulp audio excerpt-find --text "warm analog pad" --input /path/to/wavs [options]
pulp audio read-bundle <path-to-bundle> [--json]
pulp audio formats [--json]                     # List registered file readers and writers with their limits
pulp audio sampler-mip build <source.wav|source.aiff> [--levels 1|2] [--json]
pulp audio inspect <file> [--json] [--include-metadata-text] [--absolute-paths]
pulp audio inspect <file> --raw --format <s8|u8|s16|s24|s32|f32|f64> --channels <n> --rate <hz> --endian <little|big> --offset <bytes> [--json]
pulp audio heritage validate PROFILE [--json]
pulp audio heritage canonicalize PROFILE --out FILE
pulp audio heritage inspect PROFILE [--json]
pulp audio heritage render PROFILE --fixture impulse|sine|two-tone|WAV --out WAV --report JSON [--frames N] [--block-size N]
pulp audio scope [target] --window 2048 --trigger rising-zero --channel 0 [--json scope.json]
pulp audio scope --input-wav tone.wav --window 2048 [--json scope.json] [--png scope.png]
pulp audio spectrogram <file> --png <out.png> [--fft 2048 --hop 512 --window hann --scale linear|log|mel --db-range 90 --start s --end s --channel n --width px --height px --json <sidecar> --absolute-paths]
pulp audio waveform <file> --png <out.png> [--start s --end s --channel n --width px --height px --select a,b --json <sidecar> --absolute-paths]
pulp audio validate list [--json]
pulp audio validate doctor capture.wav --loudness --lra-max 15 --json
pulp audio validate summarize <file.wav> [--json] [--absolute-paths]
pulp audio validate gate <file.wav> [--json]
pulp audio validate doctor <file.wav> [--thd] [--response f1,f2,...] [--fundamental <hz>] [--channel <n>]
pulp audio validate doctor <wet.wav> --reference <dry.wav> --phase <hz,...> [--channel <n>] [--group-delay-expect <samples> [--group-delay-tolerance <samples>]] [--json]
pulp audio validate doctor <file.wav> --aliasing --fundamental <hz> [--harmonics <n>]
    [--max-alias-hz <hz>] [--max-alias-db <dBc>] [--channel <n>] [--offset <n>]
    [--length <n>] [--json]
pulp audio validate doctor <file.wav> --sidebands --carrier <hz> --modulation <hz>
    [--max-order <n>] [--max-residual-db <dBc>] [--fft-length <n>]
    [--channel <n>] [--offset <n>] [--json]
pulp audio validate doctor <wet.wav> --latency --reference <dry.wav>
    [--reported-samples <n>] [--latency-policy delayed-null|marker]
    [--latency-tolerance <n>] [--latency-expect <n>] [--latency-max-delay <n>]
    [--latency-marker <n>] [--latency-intrinsic <n>] [--json]
pulp audio validate compare <reference.wav> <candidate.wav> [--mode null|spectral] [--tolerance <dbfs>] [--json]
pulp audio validate assert <audio-run-dir-or-assertions.json>
pulp audio compare <reference.wav> <candidate.wav> [--profile tonal-balance|added-hf|noise-roughness|graininess|stereo-width|transient-integrity] [--reference-role peer|golden] [--align none|latency|varispeed:R|stretch:R|pitch:S|ratio:auto] [--threshold <t>] [--json report.json]
pulp audio analyze <file.wav> [--json]
pulp audio plugin-inspect --plugin <bundle> [--format clap|vst3|au|auv3|lv2]
pulp audio render --plugin <bundle> --out <file.wav> (--duration-ms <n> | --duration-frames <n>) [options]
```

#### Offline DSP measurement

Use `pulp audio render` and `pulp audio validate` for reproducible, headless
plugin measurements. These commands do not open an audio device or produce
sound. Start with a deterministic stimulus, render the plug-in, then run the
analysis that answers the question you are testing.

```bash
# Feed a plug-in stepped levels with an explicit, reproducible signal
pulp audio render --plugin ./build/MyPlugin.vst3 \
  --input-signal stepped-levels:1000,-36,-6,-36 --out levels.wav \
  --duration-frames 48000 --wav-format float32

# Render a plug-in offline
pulp audio render --plugin ./build/MyPlugin.vst3 --input levels.wav \
  --out wet.wav --json render.json

# Measure transfer phase and group delay
pulp audio validate doctor wet.wav --reference levels.wav \
  --phase 750,6000 --json

# Measure latency, aliasing, sidebands, or loudness
pulp audio validate doctor wet.wav --reference levels.wav --latency --json
pulp audio validate doctor wet.wav --aliasing --fundamental 1000 --json
pulp audio validate doctor wet.wav --sidebands --carrier 1000 --modulation 7 --json
pulp audio validate doctor wet.wav --loudness --json

# Compare whole-record spectra rather than sample alignment
pulp audio validate compare reference.wav candidate.wav --mode spectral --json
```

`audio validate doctor` and `audio validate compare` return JSON with an
`available` result and a reason whenever a reading cannot be measured. Exit 0
means the requested measurement passed, exit 1 means it completed and failed
the requested threshold, and exit 2 means the input or measurement was
unavailable. The command registry in
[`docs/status/cli-commands.yaml`](../status/cli-commands.yaml) carries the
machine-readable option and MCP mapping.

`audio validate gate` is CLI-only. Its `pulp.audio.render-gate.v1` report
binds the offline WAV snapshot by SHA-256, not an inspected plug-in run.
It checks WAV format, audio data and outer chunks, not descriptive metadata
contents or bytes beyond the declared RIFF end.
Pass exits 0, measured failure 1, and unavailable input or facts 2; syntax errors exit 1.
Digital zero has a measured negative-infinity dB reading without a numeric field;
`facts.availability` explains it. The last 100 ms may be up to 3 dB louder than
the 100 ms before them; silence padding after a signal counts as no growth.
`mono_collapse` fails stereo files with identical channels, intended or not.
Missing or incomplete WAVs keep typed unavailable facts; a digest means all bytes were read.
The launcher checks the engine version first. An explicit JSON override adds
`release_pair`; only `doctor` and `compare` get the launcher's extra verdict checks.

**`pulp audio analyze`** estimates key and tempo from one complete, finite WAV.
This example creates its own 16-second PCM WAV with a repeated C-major tone
and half-second attacks, then requests the typed report:

```bash
python3 - <<'PY'
import math, struct, wave
rate = 48000
with wave.open('analysis-input.wav', 'wb') as out:
    out.setparams((1, 2, rate, 16 * rate, 'NONE', 'not compressed'))
    for frame in range(16 * rate):
        if frame >= 12 * rate:
            sample = 0.0
        else:
            t = frame / rate
            decay = math.exp(-8 * (frame % 24000) / 24000)
            sample = decay * sum(0.15 * math.sin(2 * math.pi * hz * t)
                                 for hz in (257.8125, 328.125, 398.4375))
            if frame % 24000 == 0:
                sample += 0.8
        out.writeframesraw(struct.pack('<h', round(max(-1, min(1, sample)) * 32767)))
PY
pulp audio analyze analysis-input.wav --json
```

The JSON uses `pulp.audio.analysis.v1`. A complete result exits 0 with
`available:true`, `ok:true`, sample rate, channel and frame geometry, key and
tempo estimates, confidence values and analyzer provenance. A missing, invalid
or unestimable WAV exits 2 with `available:false`, `ok:false` and a `reason`;
decoded silence retains its geometry. This command has no MCP route in the
current CLI-only batch.

**`pulp audio formats --json`** prints one object with a `readers` array and a
`writers` array, one entry per registered handler in registration order:

| Field | Meaning |
|-------|---------|
| `name` | Handler name, such as `FLAC`. The Apple platform reader is `CoreAudio`, one entry covering every codec it decodes. |
| `extensions` | Lower-case extensions with the leading dot. Empty for a handler that reports only its name. |
| `bit_depths` | Integer PCM depths. Empty for lossy formats. |
| `float_samples` | `true` when float samples are read or written (32-bit, and 64-bit for the WAV reader). |
| `sample_rates` | Allowed rates. Empty means any positive rate. |
| `max_channels` | Channel limit. `0` means the format sets none. |
| `compressed`, `lossless` | Whether the stream is compressed, and whether encoding keeps every sample. |
| `quality_options` | Writers only: `name`, `description` and `default` of each encoder setting `write()` applies. |

The output carries no schema version; fields may be added but existing ones
keep their meaning.

**Exit codes** (`audio validate`, matching `audio compare`):

| Code | Meaning |
|------|---------|
| `0` | The measurement ran and passed. |
| `1` | An error, or a check that ran and failed. |
| `2` | The analyzer refused: it could not measure this input, and stderr names why. |

`2` is distinct from `1` on purpose. "Your audio is bad" and "I could not
measure your audio" call for different responses from a script, and the
analyzers refuse rather than answer whenever the input would make the number
meaningless — silence has no fundamental to be relative to, a capture shorter
than the FFT would measure its own truncation edge, and a fundamental at or
above Nyquist has no harmonics below it. Reading a refusal as a failure is the
same mistake as reading it as a pass.

**Subcommands**:

| Subcommand | What it does |
|------------|-------------|
| `model list` | List all registered audio models with backend and tags |
| `model status` | Show the configured model, resolved checkpoint, and whether it is loadable |
| `model activate <id>` | Activate an installed audio model and persist the state file |
| `excerpt-find` | Rank WAV windows deterministically from a text query, then emit an excerpt bundle with backend metadata |
| `read-bundle` | Pretty-print a previously emitted excerpt bundle |
| `sampler-mip build` | Build streamed-sampler octave mips with Pulp's 140 dB decimator; publish immutable source-and-payload-hash-addressed WAVs, then atomically replace and self-verify the `.pulpmip` manifest |
| `heritage validate` | Strictly parse a versioned sampler Heritage profile; `--json` emits stable `status`, `field_path`, and `profile_status` diagnostics |
| `heritage canonicalize` | Validate and atomically write the canonical profile JSON bytes used by Pulp's parser, writer, and digest boundary |
| `heritage inspect` | Print the neutral profile ID, schema, digest, declared host rate, typed block counts, active mechanisms, stateful seeds, capabilities, prepared latency, profile clock/live source-consumption ratio, resident exemption and 4x streamed-admission bound, and clean-path-assistance policy; `--json` emits a stable object and identifies runtime note pitch as an external multiplier |
| `heritage render` | Deterministically render a built-in analytic or exact-rate mono WAV fixture through checked voice plans and the typed bus, writing Float32 WAV plus a canonical evidence report. Record-commit blocks run as a separately reported verified transaction rather than being silently composed across a rate boundary |
| `scope` | Capture `pulp.audio.scope.v1` JSON from a live standalone target or a speakerless offline WAV; offline mode can also write a PNG trace artifact |
| `inspect` | Report a file's byte layout without decoding it: regions with offsets and sizes, parsed header fields, stream facts, specification-violation warnings, and the in-memory decoder's verdict; `--json` emits `pulp.audio.file_inspect.v1`. Reads only headers, so a multi-gigabyte file costs the same as a 44-byte one |
| `spectrogram` | Display-only spectrogram PNG of an audio file (STFT over memory-mapped windows, linear/log/mel axis, fixed palette, burned-in footer) with a `pulp.audio.image.v1` sidecar. Exit `2` when there is nothing to render |
| `waveform` | Display-only peak waveform PNG from `WaveformOverview` levels with red clip markers at or above full scale, plus the same sidecar. Exit `2` when there is nothing to render |
| `validate list` | Use `--json` for `pulp.audio.validate-discovery.v1` or call `pulp_audio_validate` with only `{"operation":"list"}`. Each check reports prerequisites, MCP support, CLI availability and a next step. The separate advisory delegate reports installation status only. This listing starts no measurement engine. Unknown list flags exit 1. MCP measurements require `file` and return `exit_code` 2 if the CLI is missing. |
| `validate summarize` | Decode a WAV and print an agent-readable signal summary (peak/RMS/DC/dominant pitch); `--json` emits `pulp.audio.summarize.v1` with the input named by basename unless `--absolute-paths` |
| `validate doctor` | Read THD/THD+N (`--thd`) or spectrum magnitude (`--response`) from one WAV. Use `--phase` with a dry reference for transfer phase and group delay. Use `--latency` with paired dry/wet files to compare measured delay with a reported sample count. Aliasing (`--aliasing`) reports resolved fold components, detection floor, residual and model limits. Sidebands (`--sidebands`) classify carrier ± modulation harmonics and residual in dBc. Loudness (`--loudness`) reports LUFS/LRA/sample and true peak with per-reading availability. |
| `validate compare` | Check the worst channel of two WAVs against a dBFS limit. Use `null` for the peak sample difference or `spectral` for the RMS difference between whole-record magnitudes. |
| `validate assert` | Re-check a stored `assertions.json` (or an `audio-run/` dir holding one); exits nonzero on any failing assertion |
| `compare` | Advisory, agent-facing before/after judgment between two WAVs (measure → compare → judge). Delegates to the opt-in [Audio Quality Lab](../guides/audio-quality-lab.md) tool (no DSP links into the CLI); level-matches, runs one `--profile` axis (`tonal-balance` \| `added-hf` \| `noise-roughness` \| `graininess` \| `stereo-width` \| `transient-integrity`), prints a typed evidence envelope + verdict. Exits nonzero **only** when it could not measure (invalid), never for a judgment — distinct from the pass/fail `validate compare` gate. Prints an install hint + exit 1 when the tool is absent |
| `plugin-inspect` | Load a third-party plugin in a disposable worker and emit `pulp.audio.plugin-inspect.v1` JSON: identity, buses, latency, tail, and every host-visible parameter's ID, plain range, current/default value, and flags |
| `render` | Render a plugin in a disposable worker (no DAW, audio device, or sound): warm up, apply initial state, settle, drive it from declarative flags, append a tail, and write int16/int24/float32 WAV. `--latency-report` additionally **proves** the plugin's reported latency against its audio |

Useful `excerpt-find` flags: `--text`, `--input`, `--model`, `--recursive`, `--top`, `--window-ms`, `--hop-ms`, `--min-score`, `--max-candidates-per-file`, `--bundle-out`, `--dry-run`. Inputs are WAV files or directories of WAV files today; unsupported files are reported as skipped. The `model`/`excerpt-find`/`read-bundle` subcommands accept `--json` for machine-readable output.

The `validate` subcommands are the offline analysis CLI over captured audio. They analyze decoded WAV files and re-check `assertions.json` manifests (or directories containing one) with the reusable `pulp::audio-analysis` library — they do **not** instantiate a plugin (the generic CLI is not tied to a `Processor`; controlled-stimulus render is the test-side `RenderScenario`). The `assertions.json` schema is a `{"schema_version", "assertions": [...]}` document where each entry names a `check` (`not_silent`, `silent`, `no_nan_inf`, `peak_below`, `frequency_near`), a `file` (relative to the JSON), and the check's named tolerance.

Aliasing and sideband Doctor runs accept only their own operation fields. A
foreign flag or empty argument returns exit 2, with the same typed JSON refusal
when `--json` is present, even if the flag appears before `--aliasing` or
`--sidebands`. These two operations admit WAV input through a strict one-open
callback and refuse a header that declares frames missing from the file. Other
validate paths retain their existing decode policy.

**Measure latency from paired captures**

Use `--latency` when a dry reference and a wet capture already exist. The
files must have the same sample rate, channel count and frame count. Pass the
host or plug-in report with `--reported-samples`, including zero. The result
uses the same latency-evidence schema as `audio render --latency-report` and
adds an `availability` status with a reason for each reading. Each WAV must fit
within 64 MiB when decoded to float and contain at most 64 channels.

```sh
pulp audio validate doctor wet.wav --latency --reference dry.wav \
    --reported-samples 13 --json
```

`delayed-null` searches for the delay that best nulls the wet file against the
dry file. Use it only for a declared bypass or fully dry path driven by
broadband noise starting from rest. Search delays from zero to
`--latency-max-delay`. The default starts at the smaller of 8192 and half the
frame count. It drops as needed to leave 64 frames for scoring and stay within
2³¹ sample comparisons. Read `max_delay_samples` for the actual search limit.
An explicit limit must fit both constraints and be between 3 and 65536 samples.
If the expected delay lies beyond the search, use a shorter recording and
set a limit that covers it. The winning
delay must explain the search window and the full capture to within −60 dB,
and beat the next integer delay by at least 12 dB in the search window.

Use `--latency-policy marker` for one known onset. The measured delay is the
output onset frame minus `--latency-marker` and `--latency-intrinsic` (both
default to zero). Each file must have one contiguous region with an absolute
sample value of at least 0.001 on any channel. Exclude unrelated clicks.

`delta_samples` is measured minus reported. Use `--latency-expect` to
check the report against an intended value too. Both checks allow
`--latency-tolerance` samples of error (default zero). A measured mismatch
exits 1. A missing report,
ambiguous delay, non-finite sample, mismatched pair or unsupported policy exits
2 with the reason preserved in JSON. Paired files cannot prove that a host
latency query remained stable during the render. Use `audio render
--latency-report` for that direct bundle-level observation.

In MCP, call `pulp_audio_validate` with
`{"operation":"latency","file":"wet.wav","reference":"dry.wav","reported_samples":13}`.

**Compare two captures**

Use `null` (the default) to catch changes in timing, phase or polarity.
Use `spectral` when a change in phase alone is acceptable. Both preserve gain.
Pass the reference first and the candidate second.

```sh
pulp audio validate compare reference.wav candidate.wav --mode spectral --tolerance -60 --json
```

In MCP call `pulp_audio_validate` with
`{"operation":"compare","reference":"reference.wav","file":"candidate.wav","mode":"spectral","tolerance":-60}`.
Use finite samples and match rates, channel counts and frame counts.
Spectral and JSON comparisons refuse WAVs with missing frames, even if
the readable part matches the other file.
Spectral accepts 1 to 4,194,304 frames. Include the complete tail.
A shifted impulse has the same magnitude spectrum, but truncating a
shifted waveform can change it. A spectral pass alone cannot establish
sample alignment or polarity.

For each channel, spectral takes an unscaled double-precision FFT of all
`L` frames, padded with zeros to the next power of two `N`. It retains
DC and applies no taper. Subtract bin magnitudes, square the differences
and sum them, counting DC and Nyquist once and other positive bins twice.
The RMS distance is `sqrt(sum / (N * L))` by Parseval normalization. A
silent side still counts against an active one. Channel pairs with both
RMS levels at or below −200 dBFS are unavailable. If all pairs are silent,
repeat with a signal above that floor.

`residual_dbfs` reports the worst available channel's distance, or the
peak absolute sample difference for null. `worst_channel` and the null
`worst_frame` are zero-based. Pass requires a residual strictly below
`--tolerance`. Equality fails. Defaults are −60 dBFS for spectral and
−120 dBFS for null. Spectral and JSON comparisons accept limits above
the −200 dBFS display floor through 0 dBFS inclusive.

Exit 0 means pass. Exit 1 retains the evidence for a failed assertion.
Exit 2 means the comparison could not be measured. Check `reason` and
each reading's `availability`. Unavailable measurements are omitted.
For a decode error inspect the file with `pulp audio inspect`. MCP
retains the report in `structuredContent` for both nonzero exits.
The separate `pulp audio compare` command provides an advisory judgment.

**Measure the delay of a filter at several frequencies**

Render a broadband impulse through the filter. Keep the dry impulse and
the wet response aligned on the same timeline. Include the tail in both
files. Match sample rate, frame count (2 to 524288) and channel count.
Select the same zero-based channel on each side, default 0.

```sh
pulp audio validate doctor wet.wav --reference dry.wav --phase 750,6000 --group-delay-expect 7 --group-delay-tolerance 0.01 --json
```

This checks for seven samples of lag at both frequencies. Omit the
expectation to measure without applying a limit. The tolerance defaults to
0.01 samples and applies to absolute delay error at every checkpoint.
In MCP, call `pulp_audio_validate` with
`{"operation":"phase","file":"wet.wav","reference":"dry.wav","frequencies_hz":[750,6000],"group_delay_expect":7,"group_delay_tolerance":0.01}`.

The Doctor returns the requested `checkpoints` only. The `curve` array is
empty. Ask for 1 to 128 frequencies between DC and Nyquist. Each point
includes the requested `hz` and the nearest FFT bin `measured_hz`. The FFT
uses a rectangular window and pads both records to a power of two at least
twice their length. Keep absolute group delay below half that FFT size for
unambiguous phase. A common delay cancels in the output/input ratio.

Read `availability` for each measurement. Weak reference or output energy
and transfer bins more than 60 dB below the peak can leave a gap. A gap
prevents unwrapping `phase_rad` from DC, even where delay in samples and
seconds is still valid. A failed expectation returns 1 and retains the
numbers. Missing evidence returns 2 with a reason. Unavailable readings
are omitted. MCP returns the same report in `structuredContent` and sets
`isError` for both nonzero outcomes.

`doctor --aliasing` fits the requested fundamental and harmonic series jointly. Harmonics
below Nyquist are classified as legitimate, while higher harmonics are folded and
classified as aliases. `--max-alias-hz` qualifies the audible band and defaults to
20,000 Hz. The output keeps `detection_floor_db` separate from a measured
`worst_alias_db`; a clean run omits worst-alias dB/Hz/index instead of reporting a
sentinel. Colliding or edge landings, silence, an invalid band, or a series with no
fold site return exit 2. `--harmonics` must include at least one harmonic at or above
Nyquist. Thresholds are maximum dBc values, so `--max-alias-db -80` fails a component
above -80 dBc. For low-level renders, use `--wav-format float32` so file
quantization does not become the residual-noise floor.

`doctor --sidebands` expects a steady carrier and modulation frequency. It reports
the carrier's own power, the combined carrier ± k·modulation sidebands through
`--max-order` (default 8), and residual in-band energy, all in dBc. A missing carrier,
negative modulation, invalid FFT length, or capture too short for the FFT returns
exit 2. `--max-residual-db` is a maximum dBc threshold. The two operation flags are
mutually exclusive and both operation-specific frequency fields are required.

The sideband measurement band is fixed at 20 Hz to 20 kHz. The evaluator requires
a sample rate of at least 40 kHz, so a 24 kHz spur at 96 kHz is outside this
measurement band and cannot establish a pass or failure.

The sideband gate refuses unresolved expected lines, a tolerance that claims every
usable in-band bin, a capture shorter than the requested FFT, an out-of-band or
unresolvable carrier, and impractical FFT or order sizes. A spur outside the carrier
window cannot establish carrier energy. Explicit `--modulation 0` remains the
unmodulated control, and residual bins stay available for the negative control.

Aliasing gates cover modeled harmonic orders only. For example, an injected 15.2 kHz
fold from H8 at -20 dBc is outside `--harmonics 7`. The residual then exposes a
model-limited measurement and the command returns exit 2 with `model_limited: true`.
It must not call the capture alias-free. Increase the modeled order and rerun. If the
refusal is caused by quantization residual, render the capture with
`--wav-format float32` and rerun. A
clean coherent 4.1 kHz fixture omits `worst_alias_*` scalars when no resolved peak
clears the residual, while retaining `detection_floor_db`, `noise_db`, and
per-component availability.

`validate doctor --loudness --json` reports `integrated_lufs`, `lra_lu`, and
`true_peak_dbtp` when each reading is available. It also reports the sample peak
as `sample_peak_dbfs`. The `availability` object keeps an `available` flag and
a reason for every reading, including partial results on exit 2.
The Doctor envelope also identifies `analyzer: "loudness"` and a basename
`scenario`, and uses the shared Doctor `schema_version`. By default JSON
reasons contain the input basename rather than a local absolute path.
`duration_seconds` and `frames` describe the decoded programme. A final partial
100 ms hop may be zero-padded for the meter, and `padded_frames` records how
many zeros were used. Eligibility always uses the real frame count, so a file
one sample below 400 ms cannot produce integrated LUFS and a file one sample
below 3 s cannot produce LRA. Both minima also require the corresponding
four or thirty complete hops of real samples after rounding the hop length
to the nearest frame.

Loudness range (LRA) estimates the 95th minus the 10th percentile in
0.01 LU bins. Following [EBU Tech 3342 (2023), §§3.1 and 5](https://tech.ebu.ch/docs/tech/tech3342.pdf#page=7),
the meter averages the linear energy of three-second windows at or above
−70 LUFS. It sets the relative gate 20 LU below the loudness of that mean.
Integrated LUFS has its own gate over 400 ms windows. The EBU file example
recommends at least 1.5 s of trailing silence. Pulp adds no such tail.
Only a partial final hop receives padding. Short programmes and transitions
into silence can affect the percentile estimates.

For example, run `pulp audio validate doctor levels.wav --loudness --lra-max 15 --json`
on a 48 kHz mono float WAV with a 1 kHz sine at −12 dBFS peak for 6 s
followed by −33 dBFS for 12 s. The range is about 21 LU, so the command
returns 1 and `limits.lra_max.passed` is false. A 22 LU maximum passes.
For an unavailable range, check `availability.lra_lu.reason` and capture
at least three seconds of signal above the absolute gate.

Optional limits are
`--integrated-lufs-min`, `--integrated-lufs-max`, `--lra-max`, and
`--true-peak-max`. When all required readings are available, a measured limit
failure exits 1. If any required reading is unavailable, the command exits 2
even when another measured limit fails, while preserving the failed limit and
the unavailable reading in the report. Invalid or mixed flags, non-finite or
contradictory limits, malformed input, and unreadable files also refuse with
exit 2. With `--json`, every refusal carries `exit_code`, `available`, `reason`,
and the per-reading availability map, while unavailable numeric result fields
are omitted. Empty limit tokens and underflowing values such as `1e-400` are
invalid and also return exit 2. The `methodology` field records the analyzers,
default L/R/C/LFE/Ls/Rs/Lrs/Rrs channel mapping, LFE exclusion, and padding
policy separately from the result reason. A valid WAV whose final frame is
truncated is refused before decoding, even though the low-level decoder can
recover complete frames from it.
Finite float samples above the analyzer contract limit of `1e6` are refused
before measuring, so sample peak, integrated loudness, LRA, and true peak do not
disagree. Ordinary above-0 dBFS float samples below that limit remain valid.

`sampler-mip build` is an offline asset-production command for strict ranged
WAV and uncompressed AIFF/AIFF-C sources. It rejects inputs or decoded outputs
above its explicit byte limits and fully decodes the admitted source in memory.
It produces one or two octave levels with the same
140 dB Kaiser-window decimator used by the resident sampler path, and writes
float32 WAV payloads whose filenames include both the source and payload
SHA-256 identities. Payloads are published first; the `.pulpmip` manifest is
published last by an atomic same-directory rename and reloaded before success
is reported. The manifest and float32 payloads live beside the source; a
successful replacement garbage-collects payloads owned only by the prior
manifest. Use `--max-source-bytes` and `--max-output-bytes` to lower the default
512 MiB safety limits.

With `--json`, stdout is one object containing `ok`, `source`, `manifest`, and
the `payloads` array; failures also include `error`. Success exits 0 and any
parse, admission, build, publication, or self-verification failure exits 1.
Building a valid sidecar does not relax PulpSampler's runtime admission policy:
the source must still have one or two channels and a sample rate no greater
than 192 kHz. At playback, only Hermite/Lagrange forward one-shots at an exact
positive-octave ratio may select an available mip. Loop, reverse, non-exact, and
missing-level cases stay on the base source and use the normal interpolation or
ratio-tracking-sinc policy.

For CLAP, `plugin-inspect` reports the selected descriptor's instrument and effect flags. The input and output counts are the channel widths of the first declared audio ports. A synth with no audio input reports zero inputs. A synth that also accepts external audio reports its declared input width. When the instance lacks an audio ports extension, the host retains the supplied channel counts, which default to stereo. When a missing ID falls back to the first descriptor, the host discards the previous plug-in's cached channel counts.

Routing tools should read `PluginSlot::info()` after loading. Even when the ID matches, Pulp refreshes MIDI input, MIDI output and sidechain flags from the selected plug-in. A note-effect descriptor can supply MIDI flags when note ports are unavailable. If the instance exposes note ports, the first port in each direction must support CLAP notes or MIDI for that direction to be available.

`plugin-inspect` and `render` load arbitrary vendor code only in disposable child processes with bounded timeouts. This is crash/hang containment, not a security sandbox for malicious software. `plugin-inspect` is the discovery step; its parameter IDs and plain-domain ranges feed `render`.

`render` takes an explicit `--plugin <bundle>`, drives it through `pulp::host::PluginSlot` block-by-block, writes a WAV, and emits the same `pulp::audio-analysis` metrics JSON as `validate summarize --json` (`--manifest <file>` to a file, `--json` to stdout). Drive it with `--input-signal` (below) or `--input <file.wav>`, `--param <id>=<value>[@frame]`, and `--midi note:<note>,<vel>,<on>[,<off>]`. Use `--warmup-ms`, repeatable `--initial-param <id>=<value>`, and `--settle-ms` when asynchronous initialization or parameter smoothing must finish before capture; AU defaults are conservative but configurable. `--tail-ms` continues with silent input, and `--wav-format float32` avoids analysis quantization.

Choose one `--input-signal` or the identical MCP `pulp_audio_render.input_signal`.
The original choices are `silence`, `sine:<hz>[,<dbfs>]`, `noise[:<seed>]` and
`impulse[:<frame>]`. For the following inputs use zero-based frame positions,
frequencies above zero and below Nyquist, and −200 to 0 dBFS peak per component.

| Example | What reaches the plug-in |
|---|---|
| `step:240,-12` | DC starting at frame 240 |
| `burst:1000,240,480,-12` | 1 kHz sine from phase zero for 480 frames starting at 240. Fit at least two frames inside the render. |
| `stepped-levels:1000,-36,-6,-36` | Phase-continuous sine across 2–127 levels. The stimulus frame count must divide evenly among levels. |
| `log-sweep:20,18000,-18` | Exponential sine over the stimulus, at least two frames, distinct endpoints |
| `multitone:250,-20,1000,-20,4000,-20` | Raw sum of 2–64 distinct frequency and level pairs. Leave headroom. |
| `twin-tone:60,-12,7000,-24` | Exactly two distinct tones, individually scaled |
| `pink-noise:42` | Filtered noise, scale 0.5, independent channel streams from a required unsigned 64-bit seed. Peak is unbounded by the scale. |

Use `--duration-frames` for exact boundaries. Tail frames are silent at the
input. The latency proof still uses the original noise or impulse policies.

**`--param` and `--initial-param` values are in the PLAIN parameter domain** (the parameter's native `min..max`), **not normalized `[0,1]`**. An `@frame` suffix on `--param` delivers the change sample-accurately (LV2 control ports remain block-rate by format contract). For CLAP instruments without an audio input, `render` selects zero input channels automatically when the input signal is silence. This includes MIDI-only renders. An explicit `--in-channels` or an audio source still has to match the plug-in. Use `--in-channels 0` to request a zero-input render explicitly.

#### Proving reported latency (`--latency-report`)

> For when to reach for this, when *not* to, and how far to trust the numbers,
> see the [latency-proof guide](../guides/latency-proof.md). Most plugins have
> zero latency and do not need any of this.

A plugin with nonzero latency tells the host a number, and the host slides the
whole track by it to keep everything in the session aligned. Nothing checks the
number. When the true delay and the reported delay drift apart — an FFT size
changes, a filter stage is added, an oversampling ratio is tweaked — the plugin
silently misaligns against every other track, and no build or test fails.

`--latency-report <file.json>` proves the claim: it measures the delay actually
present in the rendered output and compares it against the plugin's
`latency_samples()`.

```bash
# A bypassed plugin's output should be its input, delayed by exactly the
# latency it reports. Param 3 is PulpGain's bypass; use your own plugin's.
pulp audio render --plugin My.clap --out /tmp/o.wav --duration-ms 500 \
    --input-signal noise --param 3=1 --latency-report /tmp/latency.json
```

Two policies:

- **`delayed-null`** (the default with `noise`) nulls the output against the
  input delayed by *D*, sweeping *D*. The common window begins at the maximum
  search delay to allow filter settling. A one-sample misreport fails at
  zero tolerance. Set the plugin to pass-through, bypass or fully dry using
  `--param`. To check the start of a saved recording too, use Audio Doctor
  with `--latency --reference`.
- **`marker`** (the default with `impulse`) finds the single onset in the output
  and subtracts its position in the input. Weaker (one onset, not every sample),
  but it works for plugins that *reshape* the signal — a convolver, a filter —
  where nulling against the input is meaningless. Declare any delay the plugin
  adds that is **not** latency (leading silence in a known IR) with
  `--latency-intrinsic <n>`, so it is not charged to the latency report.

**It never guesses.** A stimulus that cannot pin the delay down comes back
`inconclusive`, never `match`: silence, a tone whose period is a whole number of
samples (delays one period apart produce identical audio), an output that is not
a delayed copy of the input at all, a non-unique marker, or a plugin whose report
*moved* mid-render. The report itself is kept separate from the measurement and
from the verdict — a plugin that reports zero because its **format cannot expose
latency at all** (Pulp's hosted LV2 slot) is `unsupported`, which is not the same
claim as "reports zero" and is never shown as verified.

**The artifact's existence is not the result.** The command exits **nonzero**
when the claim is disproven *or* when it was asked for and could not be proven —
an unprovable claim is a failed claim. Gate on the exit code, not on whether the
file appeared. The same evidence, with the same verdict, is what
`pulp_audio_render` returns over MCP with `latency: true`.

**How much to trust a pass.** The artifact carries the two numbers the verdict
was drawn from: `null_depth_db` (how completely the delayed input explained the
output — a pure delay line reaches the -200 dB floor; an STFT that reconstructs
the signal nulls to about -137 dB) and `ambiguity_margin_db` (how much worse the
best *competing* delay scored). The default policy requires a margin of at
least 12 dB. A 2 dB margin is inconclusive even if the winning delay produces
a deep null. Try a broadband noise stimulus.

**Pinning the intended value (`--latency-expect <n>`).** By default the proof is
*self-consistency*: the audio is delayed by exactly what the plugin reports,
which is all the host needs. It will not catch a plugin whose true delay **and**
report both grew together — someone doubles an FFT size and the plugin honestly
reports its new, larger latency. It is correctly compensated; it just got slower.
`--latency-expect` pins the value the plugin is *supposed* to have, so that drift
fails too. It never masks a real mismatch: if the audio and the report already
disagree, that is what you are told.

`pulp audio inspect` reports what a file's bytes say, not what they sound
like. It never decodes samples: it reads the container envelope, every region
header and the small payloads whose fields it parses, then seeks past
everything else, so the cost is a handful of reads regardless of file size.
Default output is a compact table; `--json` emits a versioned document.

A WAV whose header declares more than the file holds, such as a cut-off
download or a lying size field, is reported the way every Pulp WAV reader
decodes it. `stream.frames` counts the whole frames present,
`stream.declared_frames` holds the header's claim, `decode.truncated` is true,
and a `truncated_data` warning names the data chunk. The table shows the same
facts as "header declares N" and "truncated". A header that contradicts
itself, such as a second fmt chunk that disagrees with the first, reports
`decodable: false` with the reason.

Containers: WAV in RIFF, RF64/BW64 and Sony Wave64 envelopes (fully walked);
AIFF and AIFF-C (fully walked, facts from the same parser the AIFF reader
uses); FLAC (STREAMINFO plus the metadata-block list and the first frame
header); Ogg (pages, codec identification header, chained streams), MP3
(ID3v2, first frame, Xing/Info/VBRI and LAME delay/padding, ID3v1 and APEv2
tails) and MP4/M4A (box tree, sample description, `esds`, `stts`, `stco`/`co64`,
64-bit `mdat`) with `facts_confidence: container_only`, because a bounded read
cannot verify a lossy stream's length or priming against its audio.

Flags:

| Flag | Effect |
|------|--------|
| `--json` | Emit `pulp.audio.file_inspect.v1` instead of the table |
| `--include-metadata-text` | Lift free text (bext strings, LIST-INFO, iXML/axml, Vorbis comments, ID3 text frames, iTunes tags) into `metadata.text`. Off by default so a report can travel; `metadata.present[]` always lists which metadata regions exist |
| `--absolute-paths` | Report `input.name` as the path given instead of its basename |
| `--raw` | Treat the file as headerless PCM. Requires every one of `--format`, `--channels`, `--rate`, `--endian`, `--offset`; nothing is guessed from content. The report adds `truncated_tail_bytes` when the payload is not a whole number of frames |

Exit codes: `0` a report was written; `1` bad arguments, an unreadable file, or
a raw description that cannot apply (offset past end of file); `2` the leading
bytes match no container the inspector knows (the JSON report is still written
with `container: "unknown"`).

JSON fields:

| Field | Meaning |
|-------|---------|
| `schema` | `pulp.audio.file_inspect.v1` |
| `input.name`, `input.size` | Basename (or full path with `--absolute-paths`) and byte size |
| `container` | `wav`, `aiff`, `aifc`, `flac`, `ogg`, `mp3`, `mp4`, `raw` or `unknown` |
| `container_detail` | Envelope or brand: `RIFF`, `RF64`, `BW64`, `W64`, `FORM`, `fLaC`, `OggS`, `mpeg`, `ftyp:<brand>` |
| `profile` | WAV header family: `pcm44`, `bwf`, `float`, `extensible`, `rf64`, `w64`; `null` for other containers or compressed WAV tags |
| `conformance` | `standard` when `warnings` is empty, else `violations`. Valid BWF, float and RF64 files are standard |
| `facts_confidence` | `parsed` (the structure was walked) or `container_only` (identity plus the codec's own first-page or first-frame claims) |
| `bytes_read` | Bytes the inspector requested from the file |
| `stream` | `sample_rate`, `channels`, `bits_per_sample` (container width), `valid_bits`, `frames` (0 when not stated; for WAV, the whole frames present), `declared_frames` (WAV only, see above), `duration_seconds` (of `frames`), `encoding`, `bytes_per_frame`; `null` when the header gives no stream |
| `decode` | `decodable`, `reason` and `truncated` (see above): Pulp's WAV reader's verdict; `null` for containers without one |
| `exceeds_decode_limits` | `exceeded`, `exceeded_by[]` (`max_frames`, `max_channels`, `max_output_bytes`), the `limits` in force and the `output_bytes` the declared stream would need. A fact, not an error |
| `regions[]` | In file order: `offset`, `declared_size` (payload the header claims), `actual_size` (payload present), `id`, `kind` (`envelope`, `fmt`, `data`, `metadata`, `padding`, `unknown`), `fields` (what the specification defines for that region) and an optional `note` |
| `regions_truncated` | The walk stopped at its region cap |
| `warnings[]` | `kind`, `offset`, `detail`. Kinds are specification violations only: `envelope_size_mismatch`, `missing_pad_byte`, `duplicate_fmt`, `fmt_after_data`, `truncated_data`, `sentinel_size_without_ds64`, `chunk_overlap`, `chunk_past_eof`, `extensible_mask_channel_mismatch`, `valid_bits_above_container`, `ds64_size_mismatch` (an RF64 data size field and its ds64 entry disagree) |
| `metadata.present[]` | `id`, `offset`, `size` of every metadata region, always |
| `metadata.text[]` | `region`, `key`, `text`; present only with `--include-metadata-text` |
| `truncated_tail_bytes` | Raw mode only: bytes after the last whole frame |
| `error` | Present when the inspector could not proceed (unreadable file, raw offset past end) |

The byte-span report behind the verb is `pulp::audio::inspect_audio_file_layout`
in `core/audio/include/pulp/audio/audio_file_layout.hpp`, testable without the
CLI; the file-backed overload adds positional reads on top of it.

`pulp audio validate summarize --json` prints `pulp.audio.summarize.v1`: the
`schema`, `schema_version`, `scenario` (the input's basename unless
`--absolute-paths`), `sample_rate`, `frames`, `num_channels` and per-channel
`channels[]` metrics. When a WAV declares more than the in-memory decoder
admits, `summarize` names the limit on stderr instead of calling the file
corrupt, and points at `inspect` for the header facts.

#### Spectrogram and waveform images (`audio spectrogram`, `audio waveform`)

Both verbs produce an image an agent or a person can look at, plus a JSON
sidecar that says exactly what was drawn. They are **display only**: nothing
they emit participates in any verdict, gate or comparison. Measurements come
from `audio validate`, `audio compare` and the analysis library.

```bash
pulp audio spectrogram take.wav --png take.png --scale log --start 12 --end 18
pulp audio waveform take.wav --png take-wave.png --select 12,18
```

Input is read through `MemoryMappedAudioReader` in fixed windows, so a
multi-hour WAV, AIFF, FLAC, MP3 or Ogg file renders with memory bounded by the
window and never goes through the whole-file WAV decoder (which caps at
100,000,000 frames). A FLAC or Ogg stream whose header gives no length, and
the platform decoders, are decoded **whole-file once**: memory is then bounded
by the decoded file, not the window, and the verb prints a one-line `note:` on
stderr saying so. MP3 seeks backward by decoding forward from the start, so a
late `--start` costs time, not memory. Lossy decoders on Apple platforms are CoreAudio and the sidecar says
so. Float input above 0 dBFS is drawn clamped and reported unclamped; nothing
is normalized.

Common flags:

| Flag | Meaning |
|------|---------|
| `--png <out.png>` | Output image (required). Must not be the input file. |
| `--json <sidecar>` | Sidecar path (default `<out.png>.json`). Must not be the input or the PNG. |
| `--start <s>` / `--end <s>` | Time range in seconds; `--end` is clamped to the file's end. `--start` at or past the end, or `--end <= --start`, is an error. |
| `--channel <n>` | Channel index to render (default `0`); out of range is an error that names the channel count. |
| `--width <px>` / `--height <px>` | Plot area size in pixels (axes, ticks and footer are added around it). Defaults: spectrogram 1024x384, waveform 1024x192. |
| `--absolute-paths` | Write full paths into the sidecar instead of basenames. The footer burned into the image is always the basename. |

Spectrogram flags: `--fft <n>` (power of two, at least 16; default 2048),
`--hop <n>` (1..fft; default 512), `--window rectangular|hann|hamming|blackman|flat_top|kaiser`
(default `hann`; the coefficients are the coherent-gain-normalized windows from
`audio_spectrum.hpp`, so a full-scale sine reads 0 dBFS at its bin through any
of them), `--scale linear|log|mel` (default `linear`; `mel` is the HTK
convention `2595 log10(1 + f/700)`, which librosa calls `htk=True`), and
`--db-range <dB>` (dynamic range shown below 0 dBFS; default 90). The axis
and palette are core's spectrogram display math (`pulp::signal::FrequencyAxis`
with the first non-DC bin as the log floor, and the `inferno` `ColorMapper`
ramp, which is monotone in luminance). Each image column holds the peak over
the STFT frames it covers; a trailing partial frame is dropped rather than
zero-padded. A range shorter than one FFT exits `2` with the fix in the
message.

Waveform flags: `--select <start>,<end>` shades a selection in seconds; both
ends must lie inside the rendered range. Peaks come from `WaveformOverview` at
a base resolution chosen for the plot width; a column whose peak reaches full
scale carries a red marker at the top and bottom edge.

Exit codes: `0` rendered; `1` usage or I/O error; `2` nothing to render (an
input with no frames, or a range shorter than one FFT).

Sidecar (`schema: "pulp.audio.image.v1"`), one object per image:

| Field | Meaning |
|-------|---------|
| `schema` | `pulp.audio.image.v1` |
| `display_only` | Always `true`. The document describes a picture, never a measurement a gate may read. |
| `verb` | `spectrogram` or `waveform` |
| `tool_version` | The CLI version that rendered the image |
| `input.name` | Input basename (full path only with `--absolute-paths`) |
| `input.sha256` | SHA-256 of the input bytes, so the image can be matched back to its file |
| `input.sample_rate`, `input.channels`, `input.frames`, `input.bits_per_sample` | Header facts from the reader |
| `decoder.name` | The registry reader that decoded the file (`WAV`, `AIFF`, `FLAC`, `MP3`, `OGG`, `CoreAudio`, ...) |
| `decoder.platform` | The OS the file was decoded on (`macos`, `linux`, `windows`, ...). Always present, because a platform decoder's output can differ across OS releases and a reader should not have to know which names are platform decoders |
| `time_range.start_seconds`, `end_seconds`, `start_frame`, `end_frame`, `frames`, `duration_seconds` | The rendered range after clamping |
| `channel` | The channel index rendered |
| `settings` | Spectrogram: `fft`, `hop`, `window`, `scale`, `db_range`, `db_ceiling`, `mel_convention`, `palette`, `column_reduction`, `stft_frames`, `bins`, `plot_width`, `plot_height`. Waveform: `samples_per_peak`, `peaks`, `plot_width`, `plot_height`, `clip_marker`, and `selection_seconds` when `--select` was given |
| `image.png`, `image.width`, `image.height` | Output basename (or full path) and final pixel size including axes and footer |
| `true_peak.method` | `sample_peak`: the maximum absolute sample value over the rendered range of the rendered channel only, not an oversampled inter-sample peak |
| `true_peak.linear`, `true_peak.dbfs` | That peak, unclamped (float above full scale reports above 1.0 / above 0 dBFS) |
| `true_peak.clipped` | `true` when the peak is at or above full scale |

The same images are reachable over MCP as `pulp_audio_spectrogram` and
`pulp_audio_waveform`, and the Audio Quality Lab attaches them under its
report's `advisory.artifacts` block.

`pulp audio scope` is the lower-level sample-window view. Live mode wraps
`pulp run --audio-scope-json` and may open the audio device; use
`--input-wav <path>` for speakerless offline analysis. Both paths emit the same
versioned JSON schema so CLI, MCP, and plugin agents can compare live and
offline captures without duplicating trigger or measurement logic. `--png` is
offline-only and writes a deterministic trace image of the acquired real
samples.

### Installing the CLI on Windows

Close the running tools before using `install.ps1`. Use a local NTFS
directory where `fsutil file queryFileID` can read file IDs. Use
`PULP_INSTALL_DIR` to choose the destination. `PULP_NO_MODIFY_PATH=1`
keeps the installer from changing PATH or the MCP setting. Choose a directory
without line breaks or control characters. A semicolon separates PATH entries,
so a directory with a semicolon requires this opt-out. The installer keeps
existing PATH variables expandable. If new terminals still see the old PATH,
sign out and back in.

Check `Get-Command pulp -All` in the terminal you use for measurements.
An alias, function, script or another installation can take precedence.
The installer reports what its own shell selects without running that
command. Use the printed `--help` command to reach this
installation directly. Keep the initial `&` and the quotes when changing
the arguments. A client can select its own server through `PULP_MCP_BINARY`.
Check that selection before restarting the client. The installer preserves
a separate process override when updating its managed user setting.

The installer checks the archive and the versions of `pulp.exe`,
`pulp-cpp.exe` and `pulp-mcp.exe` before replacing any current tool.
For older releases, it requires the engine from 0.78.0 and the server
from 0.102.0. It checks any included companion. Before 1.310.0 the launcher
has no version flag, so the installer checks the launcher file only.

If a replacement fails, the installer tries to restore the previous files.
If it stops during recovery, stop all installers and keep `.pulp-install`,
including `plan.json`, `old` and `undo`. Check both the file ID and SHA256
before restoring a backup or removing a newly installed file. Preserve any
file another writer may own. If ownership is unclear, install in a new
directory. Follow the printed instructions for a stale cleanup marker.

After installation, restart MCP. Use the printed launcher path with
`doctor --versions --json` to check the project.
The PowerShell installer installs CLI tools. Install the SDK separately
with `pulp sdk install --version X.Y.Z` if needed.

### sdk

**Status**: usable

Manage the pinned Pulp SDK installation at `~/.pulp/sdk*/` used by standalone projects. `pulp create` and `pulp build` already pull the SDK in transparently when needed; `pulp sdk` is the explicit control surface.

The SDK public-surface policy explains what belongs in the shared SDK and what
belongs in a consumer repository. Read
[`SDK public surface`](sdk-public-surface.md) before adding an installed public
header or changing the consumption inventory.

```bash
pulp sdk                                      # Show help
pulp sdk install                              # Download and cache the pinned SDK from GitHub releases
pulp sdk install --version 0.2.0              # Install a specific version
pulp sdk install --local                      # Build and install the SDK from the current Pulp checkout
pulp sdk install --local --profile forge-dev --print-path
                                              # Print an immutable Apple Silicon Forge-development SDK prefix
pulp sdk install --local --profile trace --print-path
                                              # Same, with Perfetto tracing compiled in
pulp sdk install --local --profile forge-dev-vellum --print-path
                                              # Same, with Pulp's UI served from the pinned Vellum
pulp sdk available                            # List SDK versions available on GitHub releases
pulp sdk status                               # Show cached and locally-built SDK versions
pulp sdk clean                                # Remove all cached SDK versions
```

Set `PULP_HOME` to relocate the SDK cache, asset cache, and config root.

### Installing the CLI on macOS and Linux

Use either `--version X.Y.Z` or `--version=X.Y.Z` to select a release.

Use `--dir="/absolute/path"` or `--dir "/absolute/path"` to select a directory.
Use `--dir=.` only if you intend to install in the current directory. An empty
value, a control character or a colon in the path stops installation.
Set `PULP_NO_MODIFY_PATH=1` to leave shell profiles untouched.

If you see `PATH selects`, the installer's shell found a different program.
It reports that path without starting it. Use the quoted path in the
installer's examples. In a new terminal check `command -v pulp` or, in fish,
`type -a pulp`. A shell alias or function can change what runs. Check the
client’s `PULP_MCP_BINARY` separately. The installer preserves an explicit
selection of another server. Restart the client after changing its selection.

The shell installer unpacks each release in a temporary directory. For
current releases, the launcher (`pulp`), native engine (`pulp-cpp`) and MCP
server (`pulp-mcp`) must all report the requested version. A failed check
leaves the existing tools in place. Resolve any missing library named in
the error, then retry with the complete archive for your platform.

Close running Pulp tools before replacing them. The installer stages
files on the destination volume and checks the paths first. If a
replacement fails or you interrupt the installer, it tries to restore
the previous files. Stop all installers before manual recovery. Keep
`.pulp-install`, including `old`, `undo` and the recovery plan in `files`
and `undo-dirs`. Preserve other writers’ files. If the state
or plan is unclear, keep the saved copies and install in a new directory.
After restoring the files, move `.pulp-install` aside before retrying.
For a stale cleanup marker, use the printed command to remove only the
empty marker after confirming no updater is running. Then retry.
A later SDK or optional broker failure leaves the CLI installed.

For older pins, the installer requires the engine from 0.78.0 and the server
from 0.102.0. It checks the version of each companion in the archive even
when optional. Each check allows 30 seconds for startup. Launchers before
1.310.0 lack a passive `--version` flag, so the installer only checks that
the launcher file is usable. If an old release omits the server, check the
existing `pulp-mcp` and `PULP_MCP_BINARY` before using MCP with that pin.

Set `PULP_SKIP_SDK_INSTALL=1` to skip the matching SDK. The installer
preserves project pins.
Run `pulp doctor --versions --json` inside the project to see its pin.

The installer confirms SDK metadata after a successful download or cache
lookup. It checks the downloaded entry in `pulp sdk status`, `version.txt`,
the CMake package version and the exported Pulp targets. Build the project
to test its dependencies. If the cache is incomplete, move only the named
version directory aside and run the printed retry command.

### SDK archive verification

`pulp sdk install` verifies the downloaded SDK archive against the release's `SHA256SUMS` before extracting it, under the same rules as [`pulp upgrade`](#upgrade): a mismatch or a missing manifest on a release at or above `checksum_manifest_floor` refuses the install; older manifest-less releases install with a warning.

The `forge-dev` profile is for trying newly committed Pulp DSP in a local Forge
build before publishing a versioned SDK. It is deliberately stricter than the
ordinary `--local` cache:

- The selected Pulp checkout must be completely clean, including no untracked
  files. The build runs from a temporary detached clone of that exact commit,
  so another session editing the original checkout cannot change its inputs.
- The install is keyed by the full Pulp commit and a toolchain/dependency
  fingerprint under
  `$PULP_HOME/sdk-dev/forge-v1/darwin-arm64/<sha>/<fingerprint>/`.
- It builds Release arm64 with GPU and design import enabled, and refuses the
  staged SDK unless AU, VST3, CLAP, and Standalone support are present.
- The SDK version comes from that commit's `project(Pulp VERSION ...)`, not the
  running CLI. `--version` is therefore rejected with `--profile forge-dev`.
- Publication is an atomic rename from a same-filesystem staging directory.
  Existing valid prefixes are reused; an invalid prefix is never overwritten.
- `sdk-provenance.json` marks the result as `development` and
  `distribution_eligible: false`. `find_package(Pulp)` exports that contract to
  the consumer build, and `pulp ship package|notarize|release|share` refuses the
  resulting build cache.

Use the printed path as the exact CMake package location in a fresh Forge build:

```bash
PULP_DEV_SDK="$(pulp sdk install --local --profile forge-dev --print-path)"
cmake -S /path/to/forge -B /path/to/forge/build-local \
  -DPulp_DIR="$PULP_DEV_SDK/lib/cmake/Pulp" \
  -DFORGE_ALLOW_DEVELOPMENT_SDK=ON
```

`--print-path` reserves stdout for the final absolute prefix; progress and
diagnostics go to stderr. This profile does not dynamically load DSP into an
existing Forge binary: Forge still recompiles normally against the selected SDK,
which keeps compile-time APIs and linked libraries coherent.

#### `--profile trace`

The `trace` profile is the same immutable flow with `PULP_TRACING=ON`, published
under `$PULP_HOME/sdk-dev/trace-v1/...`. It exists so that getting a traceable
SDK never requires hand-editing a CMake cache or copying a prefix into place.

Tracing is part of the SDK identity, so a traced and an untraced build of the
same commit get different prefixes and can never overwrite one another.

The staged install is rejected — and therefore never published — unless the
built artifacts really carry Perfetto:

- `PULP_TRACING` is `ON` in the build cache,
- `lib/libpulp-runtime.a` contains the retained tracing ship sentinel, and
- the exported CMake package declares `Pulp::tracing`.

That is the point of the profile. A prefix under `trace-v1/` cannot promise
tracing it lacks, which is the failure mode a hand-copied `<version>-trace`
directory produced: the name was the only claim anyone had checked.

Consumers read the capability rather than the name. `find_package(Pulp)` sets
`PULP_HAS_TRACING` from the presence of the exported target, so a build can
branch on it:

```cmake
find_package(Pulp REQUIRED)
if(NOT PULP_HAS_TRACING)
    message(FATAL_ERROR "this SDK cannot emit traces; install --profile trace")
endif()
```

Traced SDKs are development artifacts: `sdk-provenance.json` records
`"profile": "trace"` with `"tracing": true` and keeps
`distribution_eligible: false`, and `pulp ship` refuses the resulting build.

#### `--profile forge-dev-vellum`

The `forge-dev-vellum` profile is the forge-dev flow in Vellum UI mode: Pulp's
UI target names come from the Vellum SDK that `pulp.lock` pins. It configures with `PULP_UI_FROM_VELLUM_IN_TREE=ON`, the Vellum, audio,
scripted, graph and components integrations ON,
`PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF=OFF` (the mode refuses it) and
`PULP_VELLUM=pinned`, and publishes under
`$PULP_HOME/sdk-dev/forge-vellum-v1/...`.

The pinned Vellum tag and archive digest are part of the SDK identity, so a lock
change moves the prefix. A Vellum named by the caller's `CMAKE_PREFIX_PATH` or
`Vellum_DIR`, and a `PULP_UI` or `PULP_VELLUM` in the environment, are removed
from the configure. The staged install is rejected unless:

- every Vellum-mode option is `ON` in the build cache,
- the installed `PulpConfig.cmake` records `PULP_SDK_UI_FROM_VELLUM` `ON`,
- the bundled Vellum carries verified `pinned-release` provenance for the
  locked tag and digest, and
- `check_vellum_sdk_staging.py` finds the bundled Vellum identical, file by
  file, to the lock-verified release archive.

On Apple silicon, every native archive must include an arm64 slice. The
WebAssembly libraries in the pinned Vellum SDK's `web/view/lib` directory
remain byte-identical to the release. An archive skips `lipo` only when
every object has a WebAssembly header. The installer also verifies the
complete Vellum directory against the pinned archive before publication
and on every reuse, including when a concurrent install finishes first.
Keep the verified archive in the cache or point `PULP_VELLUM_SDK_CACHE`
to the archive directory. If verification fails, the command leaves the
existing SDK untouched and returns no path.

The other profiles are rejected if they serve UI from Vellum.
`sdk-provenance.json` records `"profile": "forge-dev-vellum"`,
`"ui_from_vellum": true` and the Vellum tag and digest, and keeps
`distribution_eligible: false`.

Vellum UI mode leaves the `pulp-import-design` executable unbuilt (it includes
Pulp's own view headers), while `Pulp::design-import` comes from Vellum. The
provenance therefore records `"design_importer_executable": false`, the
validator rejects a prefix that ships one, and the profile publishes without the
agent-capability handoff, which hashes that executable. A consumer that needs
the authored-HTML importer, such as Forge Designer, reports it missing.

### dev

**Status**: usable

Unified development loop. Combines `build --watch` with optional test, validate, and launch-an-app steps in a single command so you can keep one terminal open while iterating.

In a source checkout the build and test steps are focused on the working diff by default (see [`pulp affected`](#affected)); `--all` builds every target and runs every test, `--target` and `--test-filter` always win, and a watch loop re-selects before every rebuild.

The live watch/relaunch loop is implemented by the C++ delegate (`pulp-cpp`).
Normal installed/source builds ship the Rust `pulp` front end with that sibling
delegate, so `pulp dev` forwards to the full watch loop when `pulp-cpp` is
available. If the delegate is unavailable or fallthrough is disabled, the Rust
fallback runs one configure/build pass, optionally runs tests, optionally
launches once, and prints a watch-loop stub notice instead of watching for
changes. The `--validate` and `--allow-unsupported-sdk` dev-loop behavior is
therefore part of the delegated C++ path.

```bash
pulp dev                                      # Watch and rebuild
pulp dev --test                               # Watch, rebuild, run tests
pulp dev --test --test-filter=Knob            # Watch, rebuild, run tests matching Knob
pulp dev --test --validate                    # Watch, rebuild, test, and validate built plugins
pulp dev --run pulp-gain-standalone           # Watch, rebuild, relaunch app on each rebuild
pulp dev --hot-dsp --run my-reloadable-standalone  # Watch, rebuild, live DSP hot-swap (no relaunch)
pulp dev --design ui.js                       # Watch, rebuild pulp-design-tool, relaunch with ui.js
pulp dev --target pulp-format                 # Pass --target to cmake --build
pulp dev --run my-app -- --arg1 --arg2        # Arguments after `--` go to the launched binary
pulp dev --allow-unsupported-sdk             # Bypass the CLI-vs-project SDK guard (unsupported)
```

Flags:

| Flag | Description |
|------|-------------|
| `--graph-file FILE` | Apply changed `.pat`/`.pulpgraph` through the existing controlled graph authority; see [graph-file reload](../guides/graph-file-reload.md). Requires the C++ delegate. |
| `--graph-instance ID`, `--graph-grant ID`, `--graph-generation N` | Exact enrolled instance, consent grant and expected graph generation; all required with `--graph-file`. |
| `--graph-watch-polls N` | Stop after 1..120 graph watch polls (500 ms each). |
| `--test`, `-t` | Run tests after each successful watch build, or after the Rust fallback's one build pass |
| `--test-filter=PATTERN` | Run only tests matching PATTERN (implies `--test`) |
| `--validate` | Delegated C++ path: run quick plugin dlopen validation after build |
| `--run TARGET` | Launch TARGET from the build dir; delegated watch mode relaunches on rebuild, Rust fallback launches once |
| `--hot-dsp` | With `--run`: keep the launched app alive across rebuilds so its `ReloadableShell` watcher hot-swaps the rebuilt DSP logic library in place instead of a process relaunch (live DSP dev loop — edit → audible without losing audio/UI state). Requires `--run`. |
| `--design SCRIPT` | Build `pulp-design-tool` and launch it with SCRIPT; delegated watch mode relaunches on rebuild, Rust fallback launches once |
| `--target T` | Pass `--target T` to `cmake --build` |
| `--allow-unsupported-sdk` | Delegated C++ path: bypass the CLI-vs-project SDK compatibility guard and continue anyway (unsupported) |
| `--no-dev-shared` | Link plug-in modules statically instead of against the development-only shared Pulp runtime |
| `-- args...` | Arguments passed to the launched app |

In an SDK project on macOS, `pulp dev` links plug-in modules against one development-only shared Pulp runtime (`-DPULP_DEV_SHARED_UI=ON`), so a one-file edit relinks a module of about a megabyte instead of the full static image, and it reconfigures an existing build dir to match. `--no-dev-shared` or `PULP_DEV_SHARED_UI=0` keeps static links. The Pulp source checkout keeps static links unless `PULP_DEV_SHARED_UI=1` asks, because its own tests inspect example and fixture modules as they ship. The ship commands refuse dev-shared artifacts; `pulp build` switches the dir back. See [Fast plug-in relinks](../guides/build.md#fast-plug-in-relinks-pulp_dev_shared_ui).

`pulp dev` runs the same active-project compatibility preflight as `pulp build`. If the project pins an SDK or `cli_min_version` newer than the installed CLI, the command stops before SDK resolution/build and points at `pulp upgrade --install --to X.Y.Z` with the Rust launcher.

### loop

**Status**: experimental

Leveraged-prototype focus mode. `pulp loop` is the explicit "I'm in single-platform iteration mode" marker. It records the focus platform in `~/.pulp/config.toml` under `[loop]` so the user can leave the mode and return to cross-platform iteration deliberately, then runs the normal watch + rebuild loop using the current project's build configuration. Surrounding tooling can read the advisory focus marker when it needs platform-specific behavior; `pulp loop` itself does not rewrite the build graph.

In a source checkout the build and test steps are focused on the working diff by default (see [`pulp affected`](#affected)); `--all` builds every target and runs every test, `--target` and `--test-filter` always win, and a watch loop re-selects before every rebuild.

```bash
pulp loop                           # Enter focus mode on the auto-detected host
pulp loop --platform=macos          # Mark macOS focus explicitly
pulp loop --platform=linux --test   # Mark Linux focus + run tests on every save
pulp loop --status                  # Print the current focus state
pulp loop --off                     # Restore cross-platform mode
```

Flags:

| Flag | Description |
|------|-------------|
| `--graph-file FILE` | Apply changed `.pat`/`.pulpgraph` through the existing controlled graph authority; see [graph-file reload](../guides/graph-file-reload.md). Requires the C++ delegate. |
| `--graph-instance ID`, `--graph-grant ID`, `--graph-generation N` | Exact enrolled instance, consent grant and expected graph generation; all required with `--graph-file`. |
| `--graph-watch-polls N` | Stop after 1..120 graph watch polls (500 ms each). |
| `--platform=<macos\|linux\|windows>` | Override the auto-detected focus marker |
| `--off` | Restore cross-platform mode by clearing the focus marker |
| `--status` | Print the current focus state and exit |
| `--no-watch` | Persist focus state and exit without entering the watch loop |
| `--watch-issues N1,N2,...` | Recognized compatibility flag; prints a diagnostic and continues the normal loop unless `--no-watch` is also passed |
| `--ar-swap-from <ref>` | Recognized compatibility flag; prints a diagnostic and continues the normal loop unless `--no-watch` is also passed |
| `--test`, `-t` | Run tests after each successful build |
| `--test-filter=PATTERN` | Run only tests matching PATTERN (implies `--test`) |
| `--validate` | Run quick plugin dlopen validation after build |
| `--run TARGET` | Launch TARGET from build dir, relaunch on rebuild |
| `--target T` | Pass `--target T` to `cmake --build` |
| `--no-dev-shared` | Link plug-in modules statically instead of against the development-only shared Pulp runtime `pulp loop` uses on macOS, as with `pulp dev` |
| `--allow-unsupported-sdk` | Bypass the CLI-vs-project SDK compatibility guard |
| `-- args...` | Arguments passed to the launched app |

The CLI persists `[loop] focus_platform = "..."` in `~/.pulp/config.toml`. Run `pulp loop --off` (or pair with `shipyard pr` / `pulp pr`) before landing the consumer-side PR — the ship path validates cross-platform regardless, but exiting focus mode explicitly keeps subsequent local iteration honest.

See [docs/guides/focus-mode.md](../guides/focus-mode.md) for the full playbook (when to use, when not to, and how to file framework issues from a focus-mode session).

### scan

**Status**: usable

Walk the OS plug-in paths and print every VST3 / AU / AUv3 / CLAP / LV2 plug-in bundle that was found. The installed Rust `pulp scan` path is a filesystem inventory: it does not dlopen plug-ins or query factories, so names are filename-derived and vendor / version / unique-id metadata is not surfaced. The C++ delegate (`pulp-cpp scan`) still owns the rich `pulp::host::PluginScanner` metadata path.

```bash
pulp scan                           # Filesystem inventory for every supported format
pulp scan --format clap             # Scan only CLAP
pulp scan --format vst3             # Only VST3
pulp scan --format au               # Only AU v2
pulp scan --format auv3             # Only AUv3
pulp scan --format lv2              # Only LV2
pulp scan -f clap                   # Short alias for --format
pulp scan --no-load                 # Compatibility no-op on Rust; filesystem-only mode for pulp-cpp
pulp scan --in-process              # pulp-cpp: run CLAP entry points in this process, not a worker
pulp scan --help                    # Print usage; never opens any plug-in
```

Output is one line per plug-in: `[<format>]` header per section, then `<name>  <bundle-path>`.

On the Rust front end, `--no-load` is accepted for compatibility and is effectively the default behavior. On `pulp-cpp scan`, `--no-load` skips the dlopen step entirely and uses the same filename-derived inventory mode; use it when the rich path errors out with `libc++abi: terminating` or when you want a quick path-only listing.

`pulp scan --help` is handled by the Rust CLI help path and does not enumerate or load plug-ins. `pulp-cpp scan --help` has the same pre-scan help behavior, so help remains safe while diagnosing a malformed plug-in that crashes the rich metadata path.

On `pulp-cpp scan`, each CLAP bundle's entry point runs in a disposable `pulp-scan-worker` child process, so a bundle that crashes or hangs is skipped (and recorded in the caller's scan blacklist) instead of ending the scan. The worker is found beside the executable (an installed SDK's `bin/`, or `tools/scan-worker/` in a build tree) or through `PULP_SCAN_WORKER`; a group- or world-writable worker is refused. When no worker can be found, CLAP bundles are not enumerated at all and the command prints why; `--in-process` is the explicit opt-in that runs their entry points in the scanning process instead.

### host

**Status**: experimental

Load a plug-in out-of-DAW and run a short synthetic audio block through it. Smoke-tests the hosting pipeline without launching Logic, Reaper, or Ableton.

```bash
pulp host /path/to/MyPlugin.clap                       # Load a CLAP bundle
pulp host /path/to/MyPlugin.clap --format clap         # Explicit format
pulp host /path/to/MyPlugin.vst3 --format vst3
pulp host /path/to/MyPlugin.component --format au
pulp host /path/to/MyPlugin.lv2 --format lv2 --id https://example.com/plugins/my-plugin
pulp host -h                                           # Show help
```

Flags:

| Flag | Description |
|------|-------------|
| `--format <fmt>`, `-f <fmt>` | Format: `clap` (default), `vst3`, `au`, `auv3`, `lv2` |
| `--id <unique-id>` | Select a specific plug-in descriptor by URI / unique-id (used for LV2 and multi-plugin CLAP bundles) |

Prints plug-in metadata (name, vendor, version, format, parameter count) and the peak output level from a 256-sample synthetic block at 48 kHz. Exit code 0 on success, 1 if the bundle could not be loaded, 2 if `prepare()` failed.

### import

**Status**: experimental

Read an existing audio-plugin project read-only and emit a Pulp migration scaffold. Framework importers are vendor-specific add-on tools that live in their own private repos; the Pulp SDK owns only the generalized substrate — a discovery index of known frameworks, a JSON-over-stdio service-provider interface (SPI) to drive an installed importer, and the emission step (the SDK writes files; the importer only proposes a plan).

The command is **vendor-agnostic**: framework identity is runtime DATA loaded from `tools/import/known-frameworks.json`, the one place real source-framework markers appear. The SDK code names no framework and no vendor.

```bash
pulp import detect ./MyProject                                  # Rank candidates; print install hint
pulp import ./MyProject                                         # Alias for detect
pulp import install https://example.com/owner/importer.git      # Clone an add-on importer + register it
pulp import uninstall <importer-id>                             # Remove an installed importer
pulp import inspect --from <framework> ./MyProject -o ir.json   # Resolve importer → SPI analyze → ProjectIR
pulp import inspect --from <framework> ./MyProject --importer-cmd "python3 spi.py"
pulp import emit --from <framework> ./MyProject --output ./scaffold
```

Subcommands:

| Subcommand | Description |
|------------|-------------|
| `detect <dir>` | Scan the directory against the known-frameworks markers and print ranked candidates (framework id + confidence + evidence) plus the install hint for the top match. Works with **no importer installed**. |
| `install <url>` | Clone an add-on importer from a git URL with the user's own git credentials, read its `tool.json` + terms **from the cloned repo** (never from anything the SDK ships), enforce the SPI version window, run the accept-to-run terms gate, and install the tree under `~/.pulp/tools/<id>/` with an install record. Detection merges the installed importer's own `known-frameworks.json` on the next `pulp import detect`. A private repo works exactly when the user can `git clone` it. |
| `uninstall <id>` | Remove an installed importer by id: deletes the install tree under `~/.pulp/tools/<id>/`, the install record under `~/.pulp/importers/`, and any installed skill. |
| `inspect --from <fw> <dir>` | Resolve the importer (tool registry or `--importer-cmd`) and run its SPI `analyze` verb to produce a ProjectIR. When no importer is resolvable, prints the install hint and exits non-zero. ProjectIR can include `integration_requirements` for optional packages, SDK/provider options, and source assets the scaffold needs to preserve. |
| `emit --from <fw> <dir> --output <out>` | Resolves the importer, runs its SPI `analyze` then `emit` verbs to get an **EmissionManifest**, then the **SDK writes** a buildable Pulp migration scaffold under `<out>`. The importer only proposes files (generated/stub carry inline content; verbatim portable-core copies and safe source assets carry an absolute `copy_from`); the SDK materialises them, runs a framework-source output scan over every generated file, and writes `migration_status.json` + a `.pulp-import-provenance.json` marker. Skewed/symmetric source parameter curves emit as shaped `ParamRange`s (skew + symmetric fields), no longer downgraded to linear. |

**`install` flags:** `--accept-importer-terms` accepts the terms non-interactively for CI (still recorded under `~/.pulp`); `--force` reinstalls even when an up-to-date record already exists.

**Privacy invariant.** The SDK only ever knows the URL it was handed. A clone that fails is surfaced with git's own error plus a single URL-agnostic message ("could not fetch importer from the provided URL"). The SDK never states, infers, or records whether a given repository exists, or whether it is public or private — a user with access and a user without get the same SDK-authored failure text. This is what lets an importer stay entirely private: installing one by URL reveals nothing to anyone without the URL and the credentials to fetch it.

`inspect` / `emit` flags:

| Flag | Description |
|------|-------------|
| `--from <framework>` | Framework id (see `pulp import detect`) |
| `--framework-path <path>` | The user's own framework checkout (read-only; never vendored) |
| `--extra-include <dir>` | Extra include directory passed to the importer (repeatable) |
| `-o`, `--output-ir <file>` | `inspect`: write the ProjectIR JSON to a file |
| `--report <file.md>` | `inspect`: write a human-readable report |
| `--output <dir>` | `emit`: scaffold output directory |
| `--importer-cmd <cmd>` | Override importer resolution with an explicit command string |
| `--accept-importer-terms` | Accept the importer's terms of use non-interactively (CI). The acceptance is still recorded under `~/.pulp`. |

**Accept-to-run terms gate.** Before `inspect` / `emit` drives an importer, the user must give explicit affirmative acceptance of that importer's terms of use (mirrors `pulp add --accept-license`). The terms body is runtime DATA carried by the add-on importer (the SDK names no vendor and ships no terms body of its own); the SDK surfaces it, then records acceptance under `~/.pulp/importer-terms-accepted.json` keyed by importer id + a hash of the terms text. A changed terms version (new hash) re-prompts. Interactively the gate is a type-to-accept prompt; in CI pass `--accept-importer-terms`. Without a terminal and without the flag, the gate blocks with a non-zero exit rather than hanging. An importer that declares no terms passes the gate transparently.

The importer is resolved against `tools/packages/tool-registry.json`: an importer tool declares the `frameworks` it handles plus `spi_min` / `spi_max` (the SPI version window) and `sdk_min` / `sdk_max`. The SDK negotiates the SPI version on every call and fails loudly on a mismatch ("upgrade Pulp" / "upgrade the importer") rather than misbehaving silently. The data contracts are `tools/import/schemas/project-import-ir-v0.schema.json` and `tools/import/schemas/import-spi-v0.schema.json`.

**Who writes what (provenance boundary).** The importer is a separate add-on and never writes into the user's tree — it returns an EmissionManifest over the SPI `emit` verb. The **SDK** writes every file, and before writing each `generated` file it runs a framework-source OUTPUT denylist scan (sourced from the known-frameworks content markers) that rejects framework source or vendor banners; a `copied-user-file` is the user's own DSP, copied verbatim and recorded in provenance, so it is exempt. A misbehaving importer therefore cannot smuggle framework code into the scaffold. The SDK also writes `migration_status.json` (the migration verdict + unresolved notes) and `.pulp-import-provenance.json` (importer id, framework, SPI version, emit timestamp, source-tree hash, per-file provenance).

### identity

**Status**: experimental

Manage `.pulp/identity.lock` — the committed pin of each plugin's AU 4CC, manufacturer code, AAX product code, optional VST3 FUID, and optional CLAP plugin id. The lock is the audit trail that "this plugin's host-visible identity has not silently changed". See [docs/reference/identity-lock.md](identity-lock.md) for the schema and Track 3.12 of the macOS plugin-authoring plan for the rationale.

```bash
pulp identity record                              # Write/refresh .pulp/identity.lock
pulp identity record --allow-identity-change      # Accept drift and overwrite the lock
pulp identity record --dry-run                    # Print what would be written
pulp identity check                               # Compare lock vs project, exit 1 on drift
pulp identity check --allow-identity-change       # Treat drift as success
```

The same check is wired into `pulp build --check-identity` so CI can fail any PR that changes a host-visible identity field without an explicit `pulp identity record --allow-identity-change` step.

### tool

**Status**: usable

Manage the third-party developer tools Pulp can optionally use (formatters, validators, importers). Tools are described in `tools/packages/tool-registry.json` and installed under `~/.pulp/tools/` — they are kept out of the system PATH so Pulp-managed installs can never clobber the system copy.

```bash
pulp tool                           # Show help
pulp tool list                      # Show every registered tool and its install state
pulp tool info video-proof          # Show one tool's install/package metadata
pulp tool info video-proof --json   # Emit the same metadata as JSON
pulp tool install clap-validator    # Download and install one tool
pulp tool install --all             # Install every tool available on the current platform
pulp tool install <id> --force      # Reinstall even if already present
pulp tool install <id> --version <v>  # Install and pin to a user-chosen version (durable override)
pulp tool install <importer>        # Install a framework importer add-on (checksummed, version-window-checked)
pulp tool install <importer> --from <path|file://...>  # Install from a local package (offline / pinned artifact)
pulp tool update <id>               # Re-install a managed tool at the latest registry pin (clears a prior override)
pulp tool update <id> --version <v> # Update and pin to a user-chosen version (durable override)
pulp tool uninstall <id>            # Remove a pulp-managed tool, or an importer (also removes its skill)
pulp tool path <id>                 # Print the absolute path to the installed tool's binary
pulp tool run <id> [args...]        # Run the installed tool with pass-through arguments
pulp tool doctor                    # Health check: which tools are installed, which are missing, which are unavailable on this platform
pulp tool doctor <id> [--run]       # Check one tool; --run executes the resolved tool path with no args

pulp add <importer>                 # Alias for `pulp tool install <importer>`
```

Install methods come from the registry — today `binary_download` (pinned release artifact), `python_pip` (pipx-style isolated install), `npm_package` (repo-local npm wrapper installed under `~/.pulp/tools/npm-packages/<id>/`), and `importer_package` (a checksummed, per-platform framework-importer archive). `pulp tool doctor` is the per-platform companion to `pulp doctor`.

**Updating and overriding a tool's version.** Every `managed_by_pulp` tool is user-updatable and version-overridable without waiting for Pulp to bump its committed registry pin. `pulp tool update <id>` re-installs the tool at the registry pin (the latest known-good version Pulp ships) and clears any prior user override; `pulp tool update <id> --version <v>` (or `pulp tool install <id> --version <v>`) re-installs at an explicit version and records it as a durable override. The active version resolves by precedence, highest first: the `PULP_TOOL_<ID>_VERSION` env var (session-scoped; id upper-cased with non-alphanumerics turned into `_`), then the durable override in `$PULP_HOME/tool-overrides.json`, then the registry `pinned_version`. `pulp tool info <id>` (and `--json`, as `active_version` / `active_version_source`) reports which version is active and where it came from. This "added tools stay user-updatable + overridable" convention — and the `validate_registry.py` check that enforces it — is documented in [extending-pulp.md](extending-pulp.md#every-added-tool-must-be-user-updatable-and-overridable). The aggregate form reports installable-but-missing tools without failing; the targeted form returns non-zero when the named tool is unknown, unavailable, or not installed. With `--run`, the targeted form executes the resolved tool path with no arguments and returns its exit code; `npm_package` entries use that path as their wrapper smoke check.

**Framework importers.** An importer is a vendor-specific add-on (described in the tool-registry with `category: "importer"`) that drives Pulp's JSON-over-stdio import SPI. Installing one is gated three ways: the importer's `[sdk_min, sdk_max]` must include the running SDK and its `[spi_min, spi_max]` window must overlap the SDK's supported import-SPI window (a mismatch fails loudly with an "upgrade Pulp" / "upgrade the importer" message); the fetched or local package's `sha256` must match the digest pinned in the registry (a mismatch refuses to install); and the importer's bundled `SKILL.md` is installed into `~/.agents/skills/<importer>/` on install and removed on uninstall. Each install is recorded under `~/.pulp/importers/<id>.json` (id, version, sha256, SDK version, SPI window, paths, terms metadata) so uninstall and version checks work, and so the importer-terms accept-gate composes with the same record. `pulp add <importer>` routes to the same install path. Use `--from <path|file://...>` to install from a local package rather than the registry URL (offline installs, pinned artifacts, CI). The producer side — how prebuilt per-platform artifacts are built, hosted, pinned per SDK release, and signed/notarized, and the bundled-libclang choice — is documented in [framework-importer-packaging.md](framework-importer-packaging.md); this CLI consumes that contract, it does not decide it.

### ui

**Status**: experimental

Build, check, or lint a deterministic owned UI source snapshot. Inside a Pulp
checkout that carries `tools/ui-build`, `pulp ui` runs that tool. Everywhere
else it forwards its arguments and exit status to `vellum ui`.

#### Finding the Vellum CLI

`pulp ui` and the other commands that moved to Vellum use the first of these
that exists:

1. `$PULP_VELLUM_CLI`. When it is set but names a missing file, nothing else is
   tried.
2. The Vellum an installed Pulp SDK carries for `pulp.lock`'s pinned version,
   `<prefix>/share/pulp/vellum-sdk/<version>/vellum_cli.py`. `<prefix>` is
   found from the real path of the running CLI, and the script runs under
   `python3` with `VELLUM_SDK_ROOT` set to that directory. Only the pinned
   version's directory is used, and only when neither that directory nor the
   script is a symlink to somewhere else.
3. For a CLI running from a build tree configured with Vellum's UI, the Vellum
   SDK that build links.
4. `vellum` on `PATH`, only when `vellum --version` reports the pinned version.

When none exists, or the one on `PATH` is another version, the command exits 2,
names the version it found and the one it needs, and prints the commands that
install the pinned Vellum:

```bash
bootstrap_dir="$(mktemp -d)"
gh release download v<version> --repo Generous-Corp/vellum --pattern install.sh --dir "$bootstrap_dir"
sh "$bootstrap_dir/install.sh" --version <version>
```

To use another version on purpose, set `PULP_VELLUM_CLI` to its path.

`pulp import-design --project <directory>` uses the pinned archive's importer
directly. In that project-import mode, `VELLUM_SDK_ROOT` and `VELLUM_BACKEND`
are cleared so the archive cannot inherit an unrelated activated SDK or
backend.

### upgrade

**Status**: usable

The installed Rust launcher checks for an update by default. To install a
release, add `--install`. Use the absolute path to the launcher you intend to
repair when more than one Pulp installation is present. If the launcher
is missing or cannot start, rerun the installer.

**Check an installed engine offline.** With the current `pulp-cpp`, run
`pulp-cpp upgrade --check-only --json`. It reports the installed version,
the cached release and its source. An empty cache gives `source=empty`.
With `PULP_UPDATE_CHECK_DISABLED=1` the source is `disabled` and `latest`
is empty. The command leaves pending upgrades and backups untouched.
The same applies to `upgrade --json` on this engine.

**Which tool handles the command?** The current Rust launcher handles every
`pulp upgrade` invocation, even with `PULP_USE_CPP=1`. If you have an older
or unidentified CLI, use `pulp upgrade --check-only` and stop. Older engines
can interpret `--json` alone as a request to install.

A direct `pulp-cpp upgrade --install` exits 2 without changing files or
starting another tool. Use the intended Rust launcher if it works. Otherwise
use the printed installer command for the engine’s directory. If the engine
cannot identify that directory, replace the placeholder with the absolute
path before running the command. With updates disabled it reports the setting
instead.

**Install a CLI release.** Check that `pulp upgrade --help` describes
`--install` and `.pulp-upgrade.lock` before choosing a release.
The Rust launcher accepts `--no-color` before or after `upgrade`. Supply an
explicit release as `--install --to X.Y.Z`. A positional version or an empty
`--to` returns exit 2 before installation.
A release launcher can repair its own version but requires `--to X.Y.Z` for
an older one, even with `--from` (only a running `-dev` launcher skips this check).

Release checks and installs use SemVer precedence, including release candidates.
Release tags and explicit targets accept one optional `v` or `V` prefix.
Notes validate both versions. An unknown launcher version requires an explicit `--to`.
Only the running launcher's `-dev` identity exempts it from downgrade protection.
The launcher checks the destination type before probing it under its upgrade reservation.
The installer scripts use a separate reservation.
A failed install preserves the update cache; check-only still caches a valid discovery.

```bash
pulp upgrade                                      # refresh the latest release, no install
pulp upgrade --check-only --json                  # use fresh cached information if available
pulp upgrade --install                            # install the latest CLI tools
pulp upgrade --install --to X.Y.Z                 # replace X.Y.Z with the release to install
pulp doctor --versions --json                     # verify the selected tools and project pin
```

The launcher resolves its installation once before checking for releases.
If a symlink changes during the check, the original destination stays
selected. The upgrade verifies the incoming tools, reserves the installation,
then publishes the files. The same reservation covers the optional macOS
broker update. A second Rust upgrade can check its archive but cannot publish
while that reservation is held. Run one updater at a time, including the
standalone installers.

For current releases, a missing, unusable or mismatched tool stops the
upgrade before replacement. A loader error can name a missing library.
Retry with a complete archive for the host. The native engine is required
from 0.78.0 and the server from 0.102.0. Launchers before 1.310.0 lack
the version flag. The upgrader checks those launchers as files and probes
any companions against the requested release.

If a destination has the wrong file type, inspect the conflicting entry
before moving it aside. If an earlier attempt left `.pulp-upgrade.lock`,
confirm no updater is active, keep the transaction backups and inspect the
installed tools. Remove only the empty lock directory before retrying.

Restart a running MCP server after an upgrade. Compare `pulp --version`,
`pulp-cpp version` and `pulp-mcp --version` in the same installation.
The project can still pin another SDK. Download an SDK separately with
`pulp sdk install --version X.Y.Z`. Setting `PULP_UPDATE_CHECK_DISABLED=1`
disables the Rust upgrade command, including installation. Check the
reported version even after a zero exit.

Before anything is extracted, the archive is checked against the release's `SHA256SUMS` asset (the manifest every release publishes beside its archives). A digest mismatch, a manifest with no entry for the archive, or a missing manifest on a release at or above the floor in `tools/scripts/release_product_matrix.json` (`checksum_manifest_floor`) refuses the upgrade and prints the expected and observed digests. Older releases without a manifest still install, with a `WARNING:` line saying the archive was not verified. A successful check prints `Verified SHA-256: <digest>`.

The Rust launcher can make a release lookup with `--check-only` if the cache is stale or missing.
Use `--install --to X.Y.Z` to install a release you already reviewed.
For migration entries, use the verified target release’s native engine.
An old engine can only see the notes embedded when it was built. Before
changing a project, check the exact hop with
`pulp-cpp upgrade --notes --json --from X.Y.Z --to A.B.C`. The Rust
`pulp upgrade --notes` response identifies the hop with an empty entries
array. It cannot establish that a release has no breaking changes.

### config

**Status**: usable

Read or write `~/.pulp/config.toml` settings.

```bash
pulp config get pr.workflow
pulp config set pr.workflow github
pulp config get update.mode
pulp config set update.mode manual
pulp config set update.check_interval_hours 12
pulp config set import_design.default_mode baked
pulp config set import_design.default_emit ir-json
pulp config set claude.send_user_file off
pulp config list
```

Supported PR workflow key:

- `pr.workflow` — one of `shipyard | github | manual` (default `shipyard`).
  `shipyard` delegates to the pinned Shipyard contributor tool, `github` uses
  the GitHub CLI (`gh`) directly, and `manual` prints instructions without
  mutating PR state. `PULP_PR_WORKFLOW` overrides this value for one command.

Supported update keys:

- `update.mode` — one of `auto | prompt | manual | off` (default `prompt`). All four modes are wired into the invocation path:
    - `auto` — silently stages the new release via `~/.pulp/pending-upgrade`; the swap completes on the next invocation.
    - `prompt` — prints a one-line banner per new version; 24h snooze via `~/.pulp/update-snooze` respected if present.
    - `manual` — prints a one-line "Run `pulp upgrade` when you're ready" notice per new version; never prompts.
    - `off` — zero network calls, zero notices. Suitable for CI and air-gapped environments.

  Changing `update.mode` clears `~/.pulp/update-snooze` so the new mode takes effect on the next invocation.
- `update.check_interval_hours` — integer hours between background checks (default `24`). The 24h default stays under the 60/hour anonymous GitHub API rate limit by a wide margin.
- `update.channel` — `stable | beta` (default `stable`). Reserved for future release-channel support; ignored today.
- `update.bump_projects` — `prompt | auto | off` (default `prompt`). Controls whether a successful `pulp upgrade` nudges the user toward `pulp project pin --all`.

Supported import-design keys:

- `import_design.default_mode` — `live | baked` (default `live`). Controls the
  default import runtime model when `pulp import-design` is run without
  `--mode`. `PULP_IMPORT_DESIGN_DEFAULT_MODE` overrides this value for one
  environment/session.
- `import_design.default_emit` — `js | ir-json | cpp` (default `js`). Controls
  the default primary artifact when `pulp import-design` is run without
  `--emit`. `PULP_IMPORT_DESIGN_DEFAULT_EMIT` overrides this value for one
  environment/session. If the default mode is `baked` and this key is unset,
  Pulp implies `ir-json`.
- `import_design.browser` — `auto | managed | system` (default `auto`).
  `PULP_DESIGN_BROWSER_MODE` overrides the config value; `PULP_DESIGN_BROWSER`
  and `--browser` are higher-precedence explicit executable paths.

Supported Claude Code plugin keys:

- `claude.send_user_file` — `on | off` (default `on`). When `on`, the Pulp
  Claude Code plugin's `SessionStart` hook injects a preference telling the
  agent to surface generated image/file artifacts (screenshots, rendered
  designs, diagrams, build outputs) with the `SendUserFile` tool so they embed
  in the Claude app, instead of only printing a path. Set `off` to suppress the
  injection. Read at session start by
  `hooks/scripts/inject-claude-prefs.sh`.

### coverage

**Status**: experimental

Run local coverage tooling that mirrors CI's `Diff coverage required` gate.

```bash
pulp coverage                  # show coverage tooling help
pulp coverage diff             # run the full local diff-coverage check
pulp coverage diff TARGET ...  # build specific test targets before checking
```

`pulp coverage diff` shells out to `tools/scripts/local_diff_cover.sh`.
Thresholds and file filters live in `tools/scripts/coverage_config.json`, the
same source consumed by the GitHub Actions coverage workflow.

Set `PULP_SKIP_DIFF_COVER=1` for docs-only or workflow-only changes where the
diff-coverage build is intentionally out of scope.

The coverage build writes tens of GB, so it refuses to start when the volume
holding `build-cov` is nearly full: it exits **3** with a message naming the
free space, the requirement, and `tools/scripts/clean_build_cov.sh` as the way
to reclaim stale coverage directories — rather than failing minutes later with
an error that never mentions disk. The floor is `min_free_disk_gib` in
`tools/scripts/coverage_config.json`; override it for one run with
`PULP_DIFF_COVER_MIN_FREE_GIB=<gib>`, or set `0` to disable the check.

### authority

**Status**: experimental

Find the native source of truth for a bounded capability family without
creating another capability catalog:

```bash
pulp authority list
pulp authority list --json
pulp authority query dsp
pulp authority query timeline --json
```

`list` reports the finite routing inventory. `query` accepts one exact
canonical ID or globally unique alias and reports the native owner, the route
available in the current context, coverage and absence semantics, and explicit
`does_not_prove` limits. JSON output also binds the answer to the resolved
registry path and root, resolution source, registry context, revision,
SHA-256, and selected SDK version when applicable. The command never
executes `query_or_validator`; those strings are descriptive directions to the
native authority. It does not copy semantic capability rows, start a live
instance, choose an instance, issue a grant, or infer support from absence.

Availability is deliberately strict:

- In a Pulp source checkout, the command reads
  `docs/status/authority-navigation.json` from that checkout and reports source
  routes.
- In a downstream project, it resolves the project's exact selected SDK from
  `pulp.toml` without downloading or materializing anything, then reads that
  SDK's `share/pulp/authority-navigation.json`. If the exact SDK is absent, the
  command fails without falling back to another installed version.
- Outside a downstream project, an SDK-installed CLI may read the registry
  adjacent to its own exact SDK. Rows whose
  native artifact is source-only report `unavailable_in_installed_context`;
  the command does not fall back to another checkout or SDK.
- The standalone CLI-only release archive does not carry the SDK registry.
  `pulp authority` therefore reports that the registry is unavailable instead
  of returning unbound or potentially stale routes. Install or select the exact
  SDK when authority navigation is required.

The live-control row routes only to `pulp control status --instance <exact-id>`.
The caller must already hold the exact broker-issued instance ID. The
navigator never invokes `pulp control instances`: that management command may
start the broker-owned ordinary Standalone host when inventory is empty.

### dsp

**Status**: experimental

The canonical DSP capability registry: which nodes the Forge bake catalogs
expose, and what each advertises as an injectable baked parameter.

```bash
pulp dsp capabilities           # summarise the surface
pulp dsp capabilities --json    # emit the canonical registry
pulp dsp capabilities --check   # validate collisions + snapshot freshness
pulp dsp capabilities --write   # regenerate the committed snapshot
```

Shells out to `tools/scripts/dsp_capability_registry.py`; the snapshot lives at
`docs/status/dsp-capabilities.json`.

**Why it exists.** Until this landed there was no machine-readable enumeration
of the DSP capability surface anywhere in the tree. Forge hand-maintained its
own registry, the test suites hand-maintained their own `kAll*` arrays, and
nothing reconciled them — so Pulp's modulation nodes grew 21 runtime controls
that Forge's registry never bound a name to. The DSP was reachable from the
catalog and unreachable from generation, and it took a Forge-side contract test
to notice, one repository downstream and one merge late. `--check` moves that
detection to the side of the boundary where the catalogs actually live.

`--check` is non-zero on any of:

- two catalog headers declaring the same type id **string**;
- one node declaring the same baked-param id twice;
- a snapshot that no longer matches the headers (i.e. a capability was added or
  changed without regenerating).

**What it deliberately does not cover.** The registry is a STATIC extraction
from the catalog headers, not a runtime reflection of constructed nodes. A
static reader cannot evaluate a callback, so a node's intrinsic latency — which
since the Round 2 integration is a `std::function<int(double)>` resolved at the
graph's sample rate — is absent rather than present-and-wrong. Two catalogs
build their params from a spec table at construction time; those nodes are
marked `baked_params_computed_at_runtime` instead of being reported as having
no controls.

### forge

**Status**: experimental

Exports the semantic Forge catalog as JSON without parsing Pulp's C++ headers:

```bash
pulp forge catalog export --json
pulp forge catalog export --check
pulp forge catalog export --write
```

Each node includes its stable key, label, description, finite realization axes,
and concrete realizations with `type_id` plus explicit axis settings. Parameter
vocabulary includes realization-scoped named choices and one numeric
`min`/`max`/`default` contract per applicable realization. Those numbers are
joined from every constructed baked node at export time; descriptors
intentionally do not duplicate them.

SDK installs carry the checked snapshot at
`share/pulp/forge-catalog.json`. Forge should read that file from the selected
SDK prefix so the vocabulary and numeric contract always match the SDK it
builds against. `--check` fails if the committed snapshot is stale or if an
expected semantic node is missing from the export.

### minos

**Status**: experimental

Minimum-OS tooling. Reports the lowest OS a build needs, read straight from the
compiled artifact — the floor is the highest minimum among everything linked in
(Pulp's libraries, the C++ runtime, your own code). See the
[Minimum OS Support](../guides/minimum-os-support.md) guide for the full
explanation.

```bash
pulp minos                              # show help
pulp minos measure <binary>             # one binary's OS floor
pulp minos sweep --sdk-prefix <path>            # rebuild + measure every consumer
pulp minos sweep --sdk-prefix <path> --dry-run  # print the sweep plan only
pulp minos update --to 0.640.0          # dry-run: bump every consumer's SDK pin
pulp minos update --to 0.640.0 --open-prs       # actually open the update PRs
pulp minos publish-runbook --to 0.640.0         # print the republish steps
```

`pulp minos measure` reads a single binary and prints `<kind> <floor>`, e.g.
`macho 13.3` (macOS 13.3), `elf 2.34` (glibc 2.34), `pe 10.0` (Windows 10). It
accepts a `.dylib`/`.so`/`.dll`, a `.a` static archive, an executable, or a
plugin bundle's inner binary. It shells out to
`tools/scripts/measure_min_os.py`.

`pulp minos sweep` rebuilds every downstream consumer against one installed SDK
(the directory containing `lib/cmake/Pulp`) and reports each project's floor next
to the SDK floor, flagging `DRIFT` when a project needs a higher OS than the SDK
declares. It exits non-zero on any build failure or drift, so it can gate a
release. Options pass through to `tools/scripts/sdk_consumer_sweep.py` (`--only`,
`--json`, `--dry-run`). The consumer list is
`planning/sdk-consumers/consumers.yaml`; per-repo build knobs are in
`tools/scripts/sdk_consumer_sweep_recipes.yaml`. The sweep needs PyYAML
(`python3 -m pip install pyyaml`).

`pulp minos update` bumps every buildable consumer's pinned SDK version to
`--to <version>`. It is **dry-run by default** — it prints the per-repo pin
changes and writes nothing. Pass `--open-prs` to actually clone each repo, apply
the edit on a branch, commit, push, and open a PR. It rewrites the common pin
forms (`pulp.toml` `sdk_version`, `find_package(Pulp X.Y.Z)`, FetchContent
`GIT_TAG`) and leaves a floating `sdk_version = "latest"` untouched. Shells out to
`tools/scripts/sdk_consumer_update.py`.

`pulp minos publish-runbook` prints the rebuild + package + publish steps for
every consumer that ships a package. It **prints only** — it never runs a build,
signs anything, or touches a release. Full auto-publish is deliberately left to
the per-repo step: each packaged demo has its own signing identity and release
process, and publishing mutates public releases.

`pulp minos measure` is also exposed to agents over MCP as the `pulp_minos`
tool; `sweep`, `update`, and `publish-runbook` are CLI-only because they clone,
build, and (optionally) open PRs across many repositories.

### gpu

**Status**: usable

Use `pulp gpu sessions [--json]` to read the newest 500 observations from
[GPU audio sessions](../guides/gpu-audio-sessions.md) on this computer.
The command works over SSH as the same user, even after the host exits.
Times are Unix milliseconds. JSON output is an array, newest first.

Run a bounded numeric or image-content probe through Pulp's existing GPU seams:

```bash
pulp gpu probe --recipe gpu-compute.magnitude.v1 --artifacts artifacts/gpu/magnitude
pulp gpu probe --recipe renderer3d.hardcoded-cube.v1 --artifacts artifacts/gpu/cube --json
pulp gpu probe --recipe threejs.multi-pass.v1 --artifacts artifacts/gpu/threejs --json
pulp gpu probe --recipe gpu-compute.magnitude.v1 --artifacts artifacts/gpu/mutated \
  --negative-control --json
```

Discover the canonical catalog before choosing a probe, including recipes that
this matched build cannot currently run:

```bash
pulp gpu recipes list
pulp gpu recipes list --symptom compute-readback-mismatch --json
pulp gpu recipes show threejs.multi-pass.v1 --json
mkdir -p "$PWD/artifacts/gpu"
pulp gpu recipes scaffold gpu-compute.magnitude.v1 \
  --output "$PWD/artifacts/gpu/magnitude-workspace" --json
```

An unfiltered `list` includes the four canonical IDs; filtered lists and `show`
return only their matched subset. Every row reports `callable` from the matched
native recipe registry. Thus a standard QuickJS release explains
the V8 plus pinned-runtime requirements for `threejs.multi-pass.v1` without
advertising it as runnable. `show` of a known conditional row succeeds because
metadata availability is not execution evidence. Bad arguments, unknown IDs,
and unknown symptom tokens return 2; catalog or scaffold I/O failures return 1.
The scaffold command accepts only an absolute, nonexistent, symlink-free output
path whose parent directory already exists. It generates an evidence-workspace
receipt, README, and empty artifacts directory from the catalog row. It does
not copy a renderer or create another recipe authority.

Every recipe declares deterministic inputs, dimensions, clock, source and
signature digests, semantic pass names, tolerances, adapter policy, and strict
artifact byte/count bounds. The result uses
[`pulp.gpu-probe-result.v1`](../contracts/gpu-probe-result-v1.schema.json) and
includes a 128-bit `gpu_evidence_id` for later Perfetto and control correlation.
Execution-capable results require a freshly random identifier; if the entropy
provider fails, the CLI emits an `unverified` exit-2 result with a
correlation-only identifier and does not run the recipe. Numeric recipes
compare real GPU readback against an independent CPU oracle. The Renderer3D
recipe uses an exact known fingerprint only on its
declared backend and a portable structural content oracle elsewhere; it never
claims cross-backend pixel identity.

Every build exposes `renderer3d.hardcoded-cube.v1`,
`gpu-compute.magnitude.v1`, and `gpu-audio.stft.v1`. A build configured with
both V8 and the pinned Three.js runtime also exposes `threejs.multi-pass.v1`;
other builds omit that ID from probe help, the callable registry, and the MCP
probe enum. Recipe metadata discovery still returns the conditional row with
`callable: false`. The Three.js
recipe evaluates the SDK's hash-verified
pinned `three.webgpu.js` runtime through V8 and the native Dawn bridge. It
captures background, intermediate swatch, and final swatch passes from one
renderer, then applies an independent C++ color-region oracle. Its seeded
negative control changes the final material channel while preserving Three.js
initialization, GPU submission, and readback, so only the intended oracle pass
fails. A CLI without V8 or authentic hardware identity returns exit 2 rather
than treating unavailable work as a pass.

The default standalone CLI release remains QuickJS-only and does not advertise
the Three.js recipe. Publishing it there is follow-up work: the release must
ship a sealed V8 provider and the Rust self-upgrader must preserve the nested
Three.js runtime, rather than installing a new delegate without its runtime.

`--negative-control` changes real shader/output behavior without bypassing GPU
submission or readback. Detection is deliberately reported as a typed `fail`
with exit 1, proving that the oracle can catch the class of error. Exit 2 means
the requested evidence is unavailable or unverified, never that skipped work
passed. Exit 1 is reserved for a validated, completed measurement; recipe
runtime exceptions, invalid internal results, and artifact-publication failures
return exit 2. With `--json`, those command failures remain a valid typed v1
`unverified` result rather than masquerading as a measured failure. Artifact
publication validates hashes and bounds before writing, refuses symlinked
paths, and renames bounded temporary files atomically relative to a pinned
directory identity.

Use `pulp doctor gpu` first for broad environment and adapter health. Use
`pulp gpu probe` when you need to localize a wrong value, pass, or intermediate
artifact. These commands remain Pulp tooling over Dawn/WebGPU; they do not add
a second renderer or change Vellum's future authority over generic rendering
primitives.

For an already-running exact product instance, the separate unified-control
snapshot is `pulp control call --instance <exact-id>
dev.pulp.gpu/health.read@1 --profile inspect-readonly --params '{}' --json`
(or MCP `pulp_control_gpu_health_read`). It reports live first-frame health but
does not run a recipe, render, trace, or prove that a canonical recipe is
callable. Conversely, a callable catalog row does not prove that a host exposes
the live operation.

### clean

**Status**: usable

Remove the build directory.

```bash
pulp clean
```

### fmt

**Status**: usable

Run `clang-format` against Pulp source files using the project root's
`.clang-format`. Walks `core/`, `examples/`, `inspect/`, `test/`,
`tools/`, and `ship/` by default, or the path arguments you pass.

```bash
pulp fmt                        # rewrite all .cpp/.hpp/.h/.mm in place
pulp fmt path/to/file.cpp ...   # restrict to specific paths
pulp fmt --dry-run              # report diffs without rewriting
pulp fmt --check                # CI-friendly alias for --dry-run
```

`pulp fmt` requires `clang-format` on `PATH`. Skips `build/`, `_deps/`,
`generated/`, and `external/` so vendored / build-output code is
untouched.

### help

Print usage information.

```bash
pulp help
```

### version

**Status**: usable

Show, bump, or check version consistency across the framework, plugin, changelog, and generated metadata surfaces.

```bash
pulp version                  # Show current SDK and project versions
pulp version --json           # Emit a machine-readable version snapshot
pulp version bump patch       # Increment patch version
pulp version bump minor       # Increment minor version
pulp version bump major --plugin  # Bump plugin version (pulp_add_plugin VERSION)
pulp version check            # Verify version consistency
pulp version check --with-bump-check  # Also run the PR version-bump gate report
```

To identify a native engine without consuming a pending upgrade, run
`pulp-cpp version` from the intended installation by absolute path. The first
line gives the SDK version compiled into that executable. A project version
on a later line describes the project in the current directory. The plain
native query skips update checks, completion notices and old binary cleanup.
Explicit `version check` and `version bump` retain their usual behavior.

The Rust user-facing CLI also supports `--json` on the default `version` view. The JSON object reports the running CLI version, Claude plugin version, plugin minimum CLI version, and discovered plugin manifest path using the same semver-compatible field shape as `pulp doctor --versions --json`.

The `bump` subcommand updates `CMakeLists.txt project(VERSION)` and adds a CHANGELOG.md entry. The SDK version constant is derived from CMake via `configure_file`, so a rebuild picks up the change automatically. Use `--plugin` to bump the `pulp_add_plugin(... VERSION ...)` line instead.

The `check` subcommand verifies:
- SDK version constant matches CMakeLists.txt
- AU Info.plist template uses a computed version integer (not hardcoded)
- CHANGELOG latest heading matches CMakeLists.txt
- Claude plugin manifest version is valid semver
- Claude marketplace top-level version matches the plugin manifest
- Claude marketplace `plugins[0].version` matches the plugin manifest
- `--with-bump-check` also runs `tools/scripts/version_bump_check.py --mode=report`

### kit

**Status**: experimental

Share reusable Pulp code, UI, and templates with a review step before they touch a project.

Use `pulp kit` for Pulp-native building blocks: DSP source, UI widgets, design tokens, templates, validation fixtures, and graph/native components. The value is practical:

- developers package real Pulp pieces once instead of copying example folders between projects;
- users and reviewers see the files, licenses, capabilities, and project changes before approval;
- agents can inspect structured metadata without running untrusted package code.

This is intentionally separate from `pulp add`. `pulp add rubberband` means "add a curated dependency from Pulp registry metadata." `pulp kit validate ./thing` or `pulp kit validate ./thing.pulpkit` means "inspect this local artifact before trusting or applying it."

The workflow is inspect, plan, verify, approve, apply:

1. `validate` / `inspect` read `pulp.package.json` and declared files only.
2. `plan` previews the project changes without writing files.
3. `verify` runs declared validation-profile checks after the plan has been reviewed; optional screenshot execution requires an explicit flag.
4. `apply --yes` writes only reviewed, owned project files and records the reviewed manifest digest.
5. `remove --yes` deletes only constrained lock-recorded kit paths under `pulp-kits/<kit-id>/...` plus the known generated lock/CMake files.

Trust rules:

- metadata commands never run package CMake, JavaScript, shell scripts, dynamic libraries, remote search, or content installers;
- `.pulpkit` and `.pulpcontent` archives must include `files.sha256.json`, and every payload file must be listed and hash-matched before the manifest is trusted;
- validation checks manifest shape, licenses, `requires.pulp`, `requires.cpp`, known Pulp module dependencies, and declared evidence hashes before plan/apply;
- `content-pack` manifests can be searched, validated, and inspected, but `pulp kit plan/apply/publish` rejects them; use `pulp content ...` for data-only packs;
- dependency packages declared by a kit resolve only through the existing curated `pulp add <id>` machinery.

```bash
pulp kit search basic --root ./fixtures/packages --lane kit --json
pulp kit search content --root ./fixtures/packages --lane content --json
pulp kit validate ./fixtures/packages/gain-dsp-kit
pulp kit validate ./fixtures/packages/basic-ui-kit --json
pulp kit inspect ./fixtures/packages/simple-plugin-template --json
pulp kit plan ./fixtures/packages/gain-dsp-kit --project .
pulp kit verify ./fixtures/packages/basic-ui-kit --project . --json
pulp kit verify ./fixtures/packages/basic-ui-kit --project . --execute-screenshots --json
pulp kit apply ./fixtures/packages/basic-ui-kit --project . --yes
pulp kit remove dev.pulp.fixtures.basic-ui-kit --project . --yes
pulp kit pack ./fixtures/packages/basic-ui-kit --output ./dist/basic-ui-kit.pulpkit
pulp kit publish ./fixtures/packages/basic-ui-kit --dry-run --json
pulp kit publish ./fixtures/packages/basic-ui-kit --dry-run --registry-manifest ./registry/pulp-registry-manifest.json --json
pulp kit init --kind source --id com.example.my-kit --dir ./my-kit
pulp create "Kit Gain" --template ./fixtures/packages/simple-plugin-template --no-build --ci
pulp create "Kit Gain" --template ./fixtures/packages/simple-plugin-template --ci
```

Package-backed templates can include generated-project tests, but those tests
are optional in standalone SDK builds unless the generated project can find
Catch2. The required review artifact is the declared generated-project diff;
the required build proof is the exported plugin/app format targets.

Subcommands:

| Subcommand | What it does |
|------------|--------------|
| `search [query]` | Search local `pulp.package.json`, `.pulpkit`, and `.pulpcontent` artifacts without executing package code; archives must pass `files.sha256.json` checks before their manifest is indexed, and results are classified as `kit` or `content` lanes |
| `validate <path>` | Validate a kit directory, content-pack directory, `pulp.package.json`, `.pulpkit`, or `.pulpcontent` archive without executing package code |
| `inspect <path>` | Print the manifest summary, capabilities, dependency package ids, and validation issues |
| `plan <path>` | Produce a reviewable project-mutation plan from a kit directory, manifest, or `.pulpkit` archive without writing files; rejects `content-pack` manifests, and dependency packages are resolved only by curated `pulp add <id>` ids |
| `verify <path>` | Run declared validation-profile checks after plan review; default mode is metadata-only, and `--execute-screenshots` explicitly renders Pulp screenshot profiles through the project screenshot tool and compares `expectedImage` baselines when declared, honoring optional `visualToleranceBytes`. In an SDK whose UI comes from Vellum there is no screenshot tool: each screenshot profile fails with `capability-unavailable`, naming `vellum screenshot --bundle <prepared Vellum authoring bundle>` for an unsized capture |
| `apply <path> --yes` | Apply a reviewed local kit plan from a kit directory, manifest, or `.pulpkit` archive: rejects `content-pack` manifests, writes `.pulp/kits.lock.json` with `manifest_sha256`, generated `cmake/pulp-kits.cmake`, declared copied files, and UI-kit interface metadata |
| `remove <kit-id> --yes` | Remove an installed kit using only `.pulp/kits.lock.json` ownership records |
| `pack <path>` | Create a `.pulpkit` or `.pulpcontent` archive with `files.sha256.json` |
| `publish <path> --dry-run` | Run the metadata-only kit publish gate: rejects `content-pack` manifests, strict manifest validation, license inventory, NOTICE-compatible license files via `exports.licenses`, human review, validation profiles, kind-specific evidence, local quality badges, compatibility summary, and optional signed canonical registry-manifest verification. Remote publishing is still disabled. |
| `init` | Scaffold a developer-oriented fixture manifest for `source`, `ui-kit`, or `template` |

Developer notes:

- `search` is local discovery only. It never fetches from a registry and never makes a result safe to apply.
- Template kits can seed a project with `pulp create "<name>" --template <kit-dir>`. The template is validated, exported files are copied, and dependency packages are never installed implicitly.
- UI kits copy scripts, tokens, and assets under `pulp-kits/<kit-id>/`. After review, attach one reviewed UI script and optional tokens/assets with `pulp_use_kit_ui(...)`; apply alone does not attach UI code.
- Graph/native kits use the same inspect/plan/apply flow. Validation requires explicit realtime claims, and signed `node-pack` kits cannot claim iOS/AUv3 support.
- Agent-authored kits need `authoring.humanReview.reviewed = true` before publish dry-run can pass.
- `pulp kit publish --dry-run` is local readiness only. It checks NOTICE-compatible license exports, validation evidence, compatibility, local quality badges, and optional signed `pulp-registry-manifest-v1`; remote publishing is disabled.

### content

**Status**: experimental

Validate and install data-only content packs for installed plugins.

Use `pulp content` for end-user data such as presets, themes, samples, sample banks, and wavetables. Plugin authors get a standard expansion-pack format instead of custom installers. Users get validation, an explicit install target, and removal that leaves their own presets alone. Agents can reject mismatched packs before install because plugins declare the content kinds they actually support.

Keep the three lanes distinct:

- `pulp add <name>` adds curated developer dependencies from the Pulp registry.
- `pulp kit ...` reviews artifacts that may transform a project.
- `pulp content ...` installs read-only data into a plugin-specific content directory.

The workflow is validate, preview, approve, install/update. Install, update, and remove require `--yes`. `.pulpcontent` archives must include `files.sha256.json`; every payload file must be listed and hash-matched before preview, install, or update.

`preview` reads the trusted `pulp.plugin-runtime.json` emitted by the plugin and reports compatibility, target plugin, accepted content kinds, and hot-reload/rescan/restart policy. `update` takes an explicit local path, not a registry name or URL, and rolls back a replaced version on failure. Content commands copy data only; they never run package CMake, JavaScript, scripts, dynamic libraries, or remote fetches. Removal deletes only the installed content-pack root, not user-created presets or edits.

Plugins opt in with `ContentRegistry` or `PresetManager`. Prefer declaring content support in CMake with `pulp_add_plugin(... CONTENT_CAPABILITIES ... CONTENT_KINDS ...)`; that generates the `pulp.plugin-runtime.json` used by agents, previews, and `ValidationHarness::validate_plugin_runtime_manifest(...)`.

Generic bundled-audio consumers declare capability
`content.sample-banks.v1`, kind `sample-banks`, and consume
`exports.sampleBanks`. A strict `pulp.sample-bank.v1` manifest maps
hash-verified relative audio paths to zones. `SampleBankMaterializer` performs
filesystem verification and decode off the audio thread, then returns one
lifetime owner for its `SampleAssetView`, `SamplePool`, and `SampleZoneMap`
readers. Namespaced `extensions` objects at bank, sample, and zone scope are
preserved across parse/write so edit documents, analysis markers, and advanced
loop metadata can evolve without destructive flattening.

```cmake
pulp_add_plugin(MySynth
    ...
    CONTENT_CAPABILITIES content.presets.v1 content.samples.v1
    CONTENT_KINDS presets samples
    CONTENT_HOT_RELOAD_KINDS presets)
```

```json
{
  "schema": "pulp.plugin-runtime.v1",
  "pluginId": "dev.example.synth",
  "content": {
    "capabilities": ["content.presets.v1", "content.samples.v1"],
    "kinds": ["presets", "samples"],
    "reload": {
      "hotReloadKinds": ["presets"],
      "manualRescanKinds": []
    }
  }
}
```

```bash
pulp content validate ./fixtures/packages/basic-content-pack --json
pulp content preview ./fixtures/packages/basic-content-pack --plugin-runtime ./build/PulpSynth.pulp.plugin-runtime.json --plugin dev.example.synth --json
pulp kit pack ./fixtures/packages/basic-content-pack --output ./dist/basic-content-pack.pulpcontent
pulp content install ./dist/basic-content-pack.pulpcontent --plugin dev.example.synth --yes
pulp content update ./dist/basic-content-pack.pulpcontent --plugin dev.example.synth --yes
pulp content list --plugin dev.example.synth --json
pulp content rescan --json
pulp content reveal dev.pulp.fixtures.basic-content-pack --plugin dev.example.synth --version 0.1.0
pulp content remove dev.pulp.fixtures.basic-content-pack --plugin dev.example.synth --version 0.1.0 --yes
```

Subcommands:

| Subcommand | What it does |
|------------|--------------|
| `validate <path>` | Validate a `.pulpcontent` archive or `content-pack` directory without executing package code. An archive is refused before extraction when its declared decompressed size exceeds the pack cap (4 GiB total, 1 GiB per entry, 65536 entries by default); `--max-pack-bytes <n>` lowers both byte caps and never raises them |
| `preview <path> --plugin-runtime <manifest>` | Preview compatibility and reload/restart policy without installing anything |
| `install <path> --plugin <id> --yes` | Copy a validated content pack into the plugin-specific user content root and update the content index with `plugin_id` and `manifest_sha256`; accepts `--max-pack-bytes <n>` |
| `update <path> --plugin <id> --yes` | Replace or add a validated local content pack, write the target plugin id and new manifest digest, and roll back a replaced version on failure; accepts `--max-pack-bytes <n>` |
| `list [--plugin <id>]` | List installed content packs |
| `rescan` | Rebuild `Content/index.json` from installed local manifests without copying, deleting, fetching, or executing package code; index entries include `plugin_id` and `manifest_sha256` |
| `reveal <package-id> --plugin <id>` | Print the installed content path |
| `remove <package-id> --plugin <id> --yes` | Remove an installed content-pack root |

### add

**Status**: usable

Add a curated third-party dependency from the Pulp package registry.

`pulp add` is intentionally narrow. Package names resolve through Pulp-controlled registry metadata, not arbitrary GitHub/GitLab URLs or manifest-bearing local paths. Use `pulp kit validate/plan/apply` for local or external Pulp-native artifacts that can transform a project.

```bash
pulp add signalsmith-stretch                       # add a package
pulp add lame --accept-license LGPL-2.0            # accept a restricted copyleft license after review
pulp add rubber-band --license-override commercial # use a separate commercial license
pulp add some-lib --platform-guard                 # add with platform guard
pulp add dr-libs --no-cmake                        # metadata only, skip CMake wiring
```

Performs license checking, platform compatibility analysis, overlap detection, CMake generation (`cmake/pulp-packages.cmake`), and updates `packages.lock.json`, `DEPENDENCIES.md`, and `NOTICE.md`. Restricted licenses require `--accept-license <SPDX>` after review. `--license-override commercial` is a project-owned assertion that separate commercial terms cover a package the registry policy would otherwise block.

Before writing anything, `pulp add` pins the package: the registry tag is resolved to a full commit and the lock records that `commit`, an `integrity` (`sha256-` digest of `git ls-tree -r -z --full-tree <commit>`, independent of git configuration, attributes and clone depth), the `license`, and any `license_acceptance`. A package that cannot be pinned is not added. The generated CMake fetches by that commit and stops the configure unless the checkout's `HEAD` is that commit, its working tree is clean, and its tree digest matches. See [the package guide](../guides/packages/README.md#lock-file) for the exact method.

### remove

**Status**: usable

Remove a previously added package.

```bash
pulp remove signalsmith-stretch
```

Cleans up the lock file, CMake declarations, and metadata entries.

### list

**Status**: usable

Show installed packages.

```bash
pulp list              # human-readable table
pulp list --json       # JSON output
```

### search

**Status**: usable

Search the package registry.

```bash
pulp search "pitch detection"
pulp search dsp
pulp search fft --format json
pulp search fft --refresh
pulp search fft --refresh --allow-unsigned-registry
```

Use `--refresh` with a query to bypass the remote-registry cache while
searching. `--format json` emits machine-readable output; omit `--format` for
the default text output.

When no project registry (`tools/packages/registry.json`) is present, search
falls back to the remote registry. Once the CLI pins a signer key
(`kPinnedRegistrySignerPublicKeyHex` in `tools/cli/package_registry_trust.hpp`),
that registry is only trusted when the `registry.json.sig` published beside it
carries an Ed25519 signature that verifies against the key; an unsigned,
tampered, or unverifiable registry is refused, and a cached copy is reused only
if it was verified when fetched. `--allow-unsigned-registry` overrides the
refusal for one invocation and prints a `WARNING:` naming the gap. While no key
is pinned, the registry is used unsigned as before and a one-line notice says
verification is enforced once a signer key is pinned. The registry owner signs
with `tools/scripts/sign_package_registry.py` (see the `packages` skill).

### update

**Status**: usable

Check for and apply package updates.

```bash
pulp update            # dry-run: show available updates and unpinned lock entries
pulp update --apply    # re-pin (new commit + integrity) and regenerate CMake
```

A lock entry written before packages were pinned (registry tag in `commit`, empty `integrity`) counts as needing an update. A package that cannot be re-pinned keeps its entry and the command exits 1.

### suggest

**Status**: usable

Context-aware package recommendations.

```bash
pulp suggest --description "pitch shifting"
pulp suggest --analyze src/my_processor.cpp
pulp suggest --alternative pffft
pulp suggest --description "onset detection" --include-license-gated
```

Suggestions omit packages that require license review or a commercial override
by default. Pass `--include-license-gated` when you explicitly want those
candidates included. `--format json` emits machine-readable output; omit
`--format` for the default text output.

### target

**Status**: usable

Manage project platform targets stored in `pulp.toml`.

```bash
pulp target list                  # show current targets
pulp target add Windows-arm64     # add a target
pulp target remove Linux-x64     # remove a target
```

Default targets (if none configured): `macOS-arm64`, `Windows-x64`, `Linux-x64`.

### audit (package extensions)

The existing `pulp audit` command now supports package-specific flags:

```bash
pulp audit --packages     # verify lock file integrity
pulp audit --platforms    # check package/platform coverage
pulp audit --licenses     # verify license compatibility
```

These flags are handled natively; without them, `pulp audit` delegates to the Python audit script as before.

### music

**Status**: experimental

Validate a deterministic, data-only music rule file. The checker refuses unknown
fields, missing required fields, invalid ranges, and chord/bar mismatches.
It accepts one file and an optional `--json`; unsupported arguments return exit
code 2. Inputs must be regular files of at most 1 MiB; larger inputs return
`file_too_large` with exit code 1. JSON findings are capped at 64 entries, including an omission notice when
needed. Field paths longer than 256 bytes are replaced with an omission message.

```bash
pulp music rules check path/to/rules.json
pulp music rules check path/to/rules.json --json
```

Render one synthesized drum hit to a mono 32-bit float WAV:

```text
pulp music drum hit (--voice <id-or-alias> | --engine <id-or-alias>) [--tone T] [--decay D] [--snap S] [--noise N] [--pitch-drop P] [--velocity V] [--seconds S] [--sample-rate Hz] -o <out.wav> [--json]
```

```bash
pulp music drum hit --voice kick --tone 0.4 -o kick.wav
```

Choose exactly one selector. Both accept an exact engine ID or an alias:
`kick` = `kick.oscillator`, `tom` = `tom.generic`, `cymbal` = `cymbal.comb`,
`membrane` = `membrane.modal`, `string` = `string.karplus-strong`, and
`zap` = `zap.cz`. The output path is required and cannot be empty. The five
named controls and `--velocity` accept finite values from 0 to 1. An engine
rejects unsupported controls before writing. See the
[per-engine control table](percussion-synthesis.md#render-a-named-drum-hit-from-the-cli).
Use `pulp music drum hit --help` or `pulp music drum hit -h` to print usage.
The default duration is one second. Set `--seconds` to a value greater than
0 and at most 30. The default sample rate is 48,000 Hz. Set `--sample-rate`
to a value from 8,000 to 192,000 Hz.
The default velocity is 0.85 for `kick.oscillator` and 1 for other engines.
An explicit `--velocity` always takes precedence.

On success, exit 0 writes the WAV and prints a summary, or a JSON object with
`engine`, `velocity`, `sample_rate`, `frames`, and `output` when `--json` is set.
An output write failure returns exit 1. Invalid or duplicate options, a
missing or empty selector/output, an unknown or unavailable engine, and an
unsupported control/engine pairing return exit 2 with a diagnostic on stderr.

## Global Flags

| Flag | Description |
|------|-------------|
| `--no-color` | Disable color output (also respects `NO_COLOR` env var) |

Color output is auto-detected based on TTY. Non-TTY environments (pipes, CI) get plain text automatically.

## Caveats

- Standalone projects are detected by walking up from the current directory looking for `pulp.toml` without `core/`.
- If both a standalone project and a parent Pulp repo are present, the standalone project wins.
- Pulp repo mode is detected by walking up from the current directory looking for a directory with both `CMakeLists.txt` and `core/`.
- Most `ship` subcommands are platform-specific: macOS signing/notarization uses
  `codesign`, `pkgbuild`, and `notarytool`; Windows signing uses `signtool`;
  Android packaging/signing uses Gradle and Android SDK build tools.
- The Rust launcher needs network access to refresh releases or download an upgrade. A current `pulp-cpp upgrade --check-only` works offline.

## bench

`pulp bench ab|fairness|report|env|controls` compares plugin bundles under an
immutable paired measurement contract. This experimental build supplies the
coordinator, statistics and report replay; platform worker suites are unavailable
(`ab`, `fairness` and `controls` exit 2). `env --json` emits unavailable platform
probes and fails its quiet gate closed (exit 3).

```sh
pulp bench ab --a A.clap --b B.clap --suite cpu --pairs 30 --out comparison
pulp bench ab --resume comparison --json
pulp bench fairness --a A.clap --b B.clap
pulp bench controls --a BenchFixture.clap --suite cpu
pulp bench report comparison --json
pulp bench env --json
```

The measurement commands accept `--format au|vst3|clap`, `--suite`, `--pairs`,
`--rates`, `--blocks`, `--stimulus`, `--state-a`, `--state-b`,
`--content-manifest`, `--gate-profile`, `--gate-cmd`, `--margin`, `--out`,
`--chunk-minutes`, `--max-attempts`, `--worker-timeout-ms`, `--allow-onscreen`,
`--bit-identical`, `--deep`, `--label-a`, `--label-b` and `--json`.
`--resume` uses the saved plan and accepts only `--json` beside it.
Controls require an explicit `--a` fixture bundle in this build.

Exit 0 is a produced report; 1 is a void batch with no verdict table; 2 is bad
input, missing worker or execution failure; 3 is an unavailable instrument.
Reports use `pulp.bench.ab.v1`. See the [plugin A/B benchmark guide](../guides/plugin-ab-bench.md)
for the exact statistics, control, worker, gate executable and journal contracts.
