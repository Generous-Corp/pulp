---
name: cli-maintenance
description: Checklist and decision tree for adding, modifying, or removing CLI commands. Keeps CLI source, slash commands, docs, and skills in sync.
requires:
  scripts:
    - tools/scripts/cli_sync_check.py
---

# CLI Maintenance

Project version pins accept at most one `v` or `V` prefix. Check numeric bounds
before comparing; overflow is an invalid pin. Keep raw diagnostic JSON values,
but display one `v`. A floating `latest` pin remains valid when an empty SDK
cache falls back to a development build's version.

## SDK reference documentation

When CLI help documents the shared SDK, keep the reusable public-surface
boundary visible in `docs/reference/sdk-public-surface.md` and link it from the
`sdk` section of `docs/reference/cli.md`. Product or example behavior belongs
to the consuming repository. A docs-only CLI reference update still runs the
CLI maintenance skill-sync check, so update this note when that boundary or its
navigation changes.

For offline audio work, keep the `audio` section's measurement examples
headless and discoverable. The reference page should point agents to
`pulp audio render`, `pulp audio validate doctor`, and `pulp audio validate
compare`, including the JSON availability/reason and exit-code contract.

Exercise the macOS and Linux shell installer in an isolated home.
A partial archive must fail
before it replaces the launcher, engine or MCP server. A cache listing
needs matching version markers and CMake target declarations. Only a
consumer build tests the libraries and dependencies.

## Project design import delegation

`pulp import-design --project` forwards to `vellum import` before resolving
the legacy `pulp-import-design` helper. Exercise both routes with the legacy
helper present, as it is in release archives. Project imports preserve the
interaction plan and strict unresolved-binding flag as well as Vellum's
exit code. Verify strict import against a Vellum CLI that provides
`--fail-on-unbound-interactions`; older bundles lack that flag.

For project imports from an unpacked SDK, `cli_delegate.cpp` checks the
pinned staging receipt, importer files and project identity before letting
Vellum find its own Python dispatcher. Setting `VELLUM_SDK_ROOT` would
select an activated installation and require its install manifest and
backend launchers. Keep that mode for an actual activation, including one
with a malformed manifest. Run `cli-vellum-design-forward` in a pinned
Vellum build and look for the real staged project import in verbose CTest
output as well as the stub arguments and exit codes.

## Silent validation

Keep plain `pulp-cpp version` ahead of update hooks. A measurement or
installation can probe a binary while an upgrade is pending. The shellout
test uses `version check` as the positive control for marker consumption.

Keep `audio validate list` ahead of the update hooks. The launcher, `pulp-cpp`
and `tools/mcp/mcp_audio_tools.cpp` read the rows from
`tools/audio_validation_catalog.inc`. This listing starts no measurement engine.
Only the list operation omits `file` in `pulp_audio_validate`.
`gate` is a CLI-only discovery row. `pulp audio validate gate FILE [--json]`
checks WAV format, audio data and outer chunks within the declared RIFF end;
it does not judge descriptive metadata contents or bytes beyond that end.
`pulp audio analyze FILE [--json]` is also CLI-only. It estimates key and tempo
from one bounded, complete, finite WAV; JSON uses `pulp.audio.analysis.v1` and
exit 2 with `available: false` when decoding or estimation is unavailable.
Keep its file acquisition on the same opened regular-file snapshot as gate,
and keep the migrated shellout target bound to its configured CLI binary.

Keep the installed launcher and MCP version checks ahead of `audio render`
and `audio validate` execution. Exercise the paired binaries with the
`pulp-audio-release-pair` test. Discovery must remain independent of a render
or analysis run.

Keep `--input-signal` and MCP `input_signal` in sync. Validate time and
frequency fields after resolving duration and rate so flag order is immaterial.
Keep legacy noise on its original sequence when adding seeded generators.

Use `pulp audio render` for offline plugin audio. Standalone smoke and plugin
validator launches pass `PULP_AUDIO_DEVICE=null` alongside their headless
settings.

For `pulp audio validate doctor`, keep operation-specific flags isolated. The
aliasing and sidebands handlers reject foreign flags and empty arguments with
typed exit 2 JSON, while summarize, phase and compare retain their legacy decode
policy. Keep the CLI and MCP operation fields synchronized through the shared
`pulp_audio_validate` route.

For AAX validation, use the shared runner and require a fresh result JSON for
each selected test. The process exit code and console banner alone cannot
confirm completion.

## Plugin benchmark delegation

`pulp bench` is C++-owned. Both front ends dispatch it before update or broker
startup, which would perturb quiet measurements and JSON output. Keep Rust help,
unchanged-argv delegation tests, C++ dispatch, the CLI manifest and the explicit
CLI-only MCP/slash classification synchronized. Platform workers are currently
unavailable; preserve exit 2 for missing workers and exit 3 for missing probes.
The coordinator and deterministic replay contract live in
`docs/guides/plugin-ab-bench.md`. Do not replace unavailable evidence with zeros.

## When to use this skill

- Adding a new subcommand to the CLI
- Changing args/behavior of an existing command
- Removing or renaming a command
- Responding to a cli-plugin-sync hook reminder
- Auditing CLI / plugin / docs consistency

## Offline command descriptions

For agent-facing offline abilities, `check_cli_mcp_parity.py` checks the help,
exact example, full command inventory, MCP listing and explicit CLI-only/live
control rulings. The separate `controls-offline-reachability` runtime test calls
the configured CLI and MCP binaries, including a pathless graph catalog call
through `tools/call`; source text alone cannot establish an enabled route.
For graph render, use a valid `audio_in` graph without an input WAV and assert
the render-specific `missing_input` code on both surfaces. Stage one child CLI
entry that forwards to the configured binary so another build product cannot
satisfy the MCP test.
Keep a missing, empty or incomplete inventory and an empty explicit CLI source
as failing static controls.

## Music drum hit

`pulp music drum hit` is a nested CLI verb in `tools/cli/cmd_music.cpp`, reached
through the existing `music` entry in `tools/cli/pulp_cli.cpp`. Keep its exact
syntax and exit contract in `docs/reference/cli.md#music` and its nested command
record in `docs/status/cli-commands.yaml` when registration is cleared. The
selectors `--voice` and `--engine` accept the same engine ID or alias domain;
exactly one is required. Aliases are `kick`, `tom`, `cymbal`, `membrane`,
`string`, and `zap`. An engine may be listed but unavailable, and a named
control may be unsupported by an available engine; both cases must refuse
before writing the output. Named controls and velocity are finite normalized
values in `[0,1]`; the duration and sample-rate limits are separate. Cover
the command's success, invalid input, unavailable engine, unsupported control,
help, and output-preservation cases in the shell-out test. Keep the existing
`music rules check` route and reference entry intact.

The six drum shell-out cases run in `pulp-test-cli-music`, which depends on
the configured `pulp-cli` and uses that binary even when `PULP_CLI_PATH` points
elsewhere. Require a missing CLI to fail a selected case; do not skip it.
After moving cases between targets, refresh the configured script-input
fragments with `script_test_inputs.py --write`, verify Vellum-mode discovery,
and run the selected cases plus a missing-binary negative.

## Doctor gating: separate capability-to-BUILD from capability-to-PUBLISH

`DoctorCheck` carries two independent flags, and picking the wrong one has
opposite failure modes:

- **`optional`** — advisory everywhere, including `pulp doctor`'s exit code. For
  things that are a speedup, not a requirement (e.g. the Google Android CLI
  accelerator).
  `git-lfs` is optional only outside a source checkout: a project made from an
  installed SDK has no LFS files, so `pulp create` must work without it. Before
  adding a required check, ask whether such a project needs the tool.
- **`release_only`** — still gates `pulp doctor`, but must NOT gate commands
  that merely build or scaffold. For credentials and capabilities needed to
  PUBLISH.

`RELEASE_BOT_TOKEN` is the worked example. It was neither flag, so it gated
`pulp create`, which then refused to scaffold a project on any machine lacking
the secret — every contributor's, since a repo secret is not theirs to set, and
every fleet host that is not the release host. The error printed a PAT
walkthrough to people who were only trying to create a project.

**Do not "fix" this class by marking such a check `optional`.** That silences it
in `pulp doctor` too, and the release-readiness signal is load-bearing: a missing
`RELEASE_BOT_TOKEN` once caused a 22-hour release drought. Add `release_only`
and let the *consuming command* decide, as `cmd_create.cpp` does:

```cpp
if (c.optional || c.release_only) { /* advisory: print, do not gate */ }
```

Equally, do not fix it by configuring the secret on more hosts — that makes the
test pass without making the behaviour correct, and spreads a release credential
to machines with no use for it.

### Doctor's environment checks live in C++, not in the Rust CLI

There are two `doctor` implementations and only one of them runs checks. The
Rust `cmd::doctor::run` (`experimental/pulp-rs/src/cmd/doctor.rs`) is native
only for `--versions --json`; **every other lane — the default check list
included — falls through to `pulp-cpp`**. The checks themselves are in
`tools/cli/cli_doctor_helpers.cpp` (`run_doctor_checks`), not in
`tools/cli/cmd_doctor.cpp`, which owns argument parsing and rendering.

So a new environment check goes in `cli_doctor_helpers.cpp`, and adding one to
the Rust crate would ship a check nobody reaches. Verify the split rather than
assuming it: run the built `./build/pulp doctor` and confirm the C++ check names
appear in its output.

The Linux development packages an SDK user needs are one table there,
`kDevPackages`. Each row is checked by preprocessing its headers with the
compiler, not with `pkg-config`, which a machine with only the documented
packages does not have. Keep the table and the install lines of
`docs/guides/platforms/linux.md` the same; the install consumer smoke runs both.

The WidgetBridge doctor row keeps its own list of the generator's input files
(`input_rels`). When the generator reads a capability table from a new header,
mirror the path there too, or the row reports a stale surface as current.

### `--only` must filter BEFORE the work, not after

`run_doctor_checks(root, standalone, only)` is also how `pulp status` gets its
`Control broker:` line, and the installer's broker health probe runs that
line. The `RELEASE_BOT_TOKEN secret` row used to make two `gh` network calls
before looking at the filter, so every `--only` caller paid about 3.7 s for a
row it discarded, longer than the installer's 3 s health deadline, and the
broker was never installed anywhere. The probe also ran plain `pulp-cpp status`,
which refuses outside a Pulp project, so a `curl | sh` from `~` could not pass
it either. Now the `gh` block sits inside its filter check, the probe runs
`pulp-cpp status --broker-only` (no project needed), and its deadline (5 s) is
set from measured startup times, not a guess. A new doctor row with a
subprocess or network call goes INSIDE its `doctor_check_matches_only_filter`
block.

### A doctor check that cannot be wrong is worse than no check

`pulp doctor`'s value rests on people believing a failing row. A check that
fires on a healthy machine trains them to skim past every row, so a probe that
cannot answer its question must stay silent rather than guess.

The `git locks` row is built to that rule. A leftover `*.lock` makes every
index- and ref-writing git command fail while reads keep working, so a checkout
can be write-dead for days while looking healthy — but a *live* lock is the
normal state during a commit. It therefore reports only when all three hold:
the lock exists, **no live process holds it** (`lsof`, in
`tools/cli/git_lock_health.cpp`), and it is older than an hour
(`PULP_DOCTOR_STALE_LOCK_MINUTES`). The holder probe is tri-state — a host that
cannot answer, including Windows and any host without `lsof`, yields `unknown`
and produces no report.

Two consequences worth keeping:

- **Remediation stays manual.** The `fix` string is deliberately prose, not an
  argv, so `--fix` prints it and refuses to run it. Deleting a lock a live
  process is about to use is worse than the stale lock it removes.
- **Cover the negative in the test, not just the positive.** The load-bearing
  case in `test/test_cli_git_lock_health.cpp` is the *held* lock that must NOT
  be reported, exercised against the real `lsof` probe — without it, a probe
  that always answered "nobody holds this" would pass every other assertion.

### The WidgetBridge freshness row hashes the generator's own input list

The `WidgetBridge generated API` row in `tools/cli/cli_doctor_helpers.cpp`
recomputes the generator's input fingerprint without running Python, so its
`input_rels` list must match `FINGERPRINT_INPUTS` in
`tools/scripts/generate_widget_bridge_api.py` exactly, in order and by path:
each relative path is hashed along with the file's bytes. Moving one of those
inputs (the capability vocabulary moved to `pulp/runtime/reload_capabilities.hpp`)
means changing the generator, the doctor list and the paths the doctor tests in
`test/test_cli_project_command.cpp` write, then regenerating the outputs. A
forwarding header left at the old path still exists, so a missed doctor path
reports the checked-in outputs as stale rather than missing.

### `pulp doctor gpu` is a typed diagnostic subcommand

`pulp doctor gpu [--no-render] [--json]` performs bounded render/readback and
compute/map work. It is not another row in the default `DoctorCheck` registry:
its four-state evidence and exit contract are distinct. Exit 0 means every
requested stage passed, exit 1 means requested work completed and a measured
assertion failed, and exit 2 means a requested stage was unavailable or its
evidence could not be verified. `--no-render` is an inventory/preflight mode:
it acquires no GPU device, runs no render or compute work, and returns
`unverified` rather than passed.

Keep adapter identity authentic. Backend selection is not hardware identity;
never infer a discrete or hardware adapter from Metal, D3D12, Vulkan, or another
backend name, and never call a null/software adapter a hardware pass. JSON uses
the installed `pulp.gpu-health-result.v1` contract.

The installed Rust `pulp` delegates this leaf to its installed sibling
`pulp-cpp`. The `pulp_gpu_doctor` MCP sub-tool resolves that installed sibling
from the MCP executable location, preserves exit 0/1/2 with the typed evidence,
and works from a directory with no Pulp checkout. Do not link the GPU render
stack into `pulp-mcp` or parse human output. Keep these surfaces synchronized:

- `tools/cli/gpu_health/**`, `tools/cli/cmd_doctor.cpp`, and Rust doctor help and
  delegation coverage
- `tools/mcp/mcp_gpu*`, tools-list/dispatch coverage, and
  `tools/scripts/cli_mcp_parity_baseline.json`
- `docs/contracts/gpu-health-result-v1.schema.json`,
  `test/fixtures/gpu-ux/**`, `docs/status/cli-commands.yaml`,
  `docs/reference/cli.md`, `docs/guides/gpu-validation-checklist.md`, and
  `.claude/commands/doctor.md`
- the `skia-gpu-build` and Pulp–Vellum routing skills plus
  `tools/scripts/skill_path_map.json`

Where Pulp's UI comes from Vellum (`ui_from_vellum()`), `doctor gpu` runs only
the GPU compute probe and forwards rendering health to `vellum diagnose-gpu`
on stderr, so its verdict is at best `unavailable` and its exit combines the
two. `pulp_gpu_doctor` then requires the `gpu-compute-magnitude` probe, holds
the exit to the compute floor (a failing compute probe exits 1; only a passing
one may exit 0), and returns Vellum's report as `structuredContent.rendering`.
Outside that build the exit must equal the verdict's, as before.

A pulp-mcp tool must not take the server down. `choc::value` throws when code
reads a member of a value that is not an object, and the GPU-health parser used
to call `hasObjectMember` on whatever `choc::json::parse` returned. When `pulp-cpp doctor gpu` printed nothing (exit
2, its reason on stderr), the throw escaped the tool handler and aborted
`pulp-mcp`, so every later request failed on a dead pipe. The parser now
refuses a non-object document, the GPU tools put the CLI's stderr in their
`malformed-cli-output` error, and `handle_request_raw` in
`tools/mcp/pulp_mcp.cpp` turns any exception a handler throws into a typed
`internal-error` result. A new parser that walks `choc` values must check
`isObject()` on the root before reading members.

This subcommand fits the existing CLI-maintenance, Skia GPU build, and routing
skills; adding a separate GPU-doctor skill would duplicate their ownership.

Keep the gpu-health selftests free of host state. `test_gpu_health_run_attestation.py`
builds throwaway git repositories and tags revisions with a lightweight
`git tag <name> <ref>`. A host with `tag.gpgsign` enabled promotes that to a
signed tag, which aborts with `no tag message?` because the fixture supplies no
message and has no editor attached, and the resulting red test names no host
condition. Fixture repositories therefore pin `commit.gpgsign` and
`tag.gpgsign` false in their own local config. Local configuration outranks
global, so prove that pinning against a hostile global config file rather than
the ambient one: a check written against the developer's own config passes
vacuously on a host that does not sign, which is every CI runner.

### A3 campaign scripts are acceptance tooling, not shipped CLI verbs

`tools/scripts/gpu_first_visible_a3_campaign.py` and
`gpu_first_visible_a3_acceptance.py` are checkout-only evidence tools. Do not
register them in the Rust/C++ command tables, CLI manifest, MCP tool list, or
slash-command inventory. Their stable automation surface is the exact Python
argv and closed JSON adapter/receipt contracts documented in
`docs/validation/gpu-first-visible-a3-acceptance.md`. A future installed verb
requires the full checklist below; a convenient script invocation is not that
authorization.

### Local GPU audio history

Keep `pulp gpu sessions` read-only in both launchers. Skip broker activation
and update hooks. Read the per-user records without starting a GPU probe.
The JSON array contains observations from multiple instances. Compare
counters only within one session.

### `pulp gpu probe` is a closed callable evidence catalog

`pulp gpu probe --recipe <id> --artifacts <absolute-dir> [--negative-control]
[--json]` localizes GPU correctness through the existing Dawn/WebGPU seams.
Advertise a recipe only after the native CLI can run it end to end with an
independent oracle, bounded hash-declared artifacts, authentic adapter
identity, and a real seeded mutation. A pinned runtime or registry row alone is
not callable capability. Exit 0 means verified pass, exit 1 means completed
measured failure, and exit 2 means unavailable or unverified. Reserve exit 1
for a validated completed measurement: recipe runtime exceptions, invalid
internal results, and artifact-publication failures are typed `unverified`
results with exit 2 when `--json` is requested.

For STFT, distinguish software adapter refusal from a forced policy before
interpreting exit 2. A refused software renderer such as Windows WARP reports
`stft_software_adapter_refused` and `unverified` on all four stages. Forced
policy returns `stft_forced_software` or `stft_forced_unavailable` with
`unavailable` before adapter selection. Check that no stage completed work.
Neither case measures GPU performance.

The Rust front delegates to its matched `pulp-cpp` sibling. The
`pulp_gpu_probe` MCP tool must spawn that sibling with an argv API rather than a
shell string, preserve typed exit 0/1/2 evidence, bind a requested negative
control to the recipe's exact mutation, and work outside a checkout. Keep these
surfaces synchronized:

- `tools/cli/gpu_probe/**`, native recipe implementations, C++/Rust help and
  delegation tests
- `tools/mcp/mcp_gpu_tools.cpp`, tools-list/dispatch/required-argument and
  fake-sibling invocation coverage, and CLI/MCP parity
- `docs/contracts/gpu-probe-result-v1.schema.json`, installed-SDK byte parity,
  release-product floors and missing-member negative controls
- `docs/status/cli-commands.yaml`, `docs/reference/cli.md`, the Claude plugin
  MCP table, and the Pulp-Vellum tooling disposition

The top-level `gpu` command has the required `/gpu` workflow in
`.claude/commands/gpu.md`. It starts with `pulp doctor gpu --json` and closed
recipe discovery, then runs a selected `pulp gpu probe` recipe and optionally
correlates the evidence through `/trace`. The typed `pulp_gpu_recipes` and
`pulp_gpu_probe` MCP tools expose the same discovery and probe workflow to MCP
clients. Keep the command file, this guidance, and the slash-command inventory
in sync; `tools/scripts/cli_sync_check.py` enforces `gpu` in
`REQUIRED_SLASH_COMMANDS`.
`pulp_gpu_recipes` links the CPU-only catalog model directly and must remain
usable without a sibling `pulp-cpp`, including in `PULP_ENABLE_GPU=OFF` builds.
Those builds keep every canonical ID visible but report execution recipes as
not callable; Renderer3D is callable only when both GPU and Scene3D were
compiled into the matched build.
An unfiltered `pulp gpu recipes list` projects all four canonical rows from the
exact configure-time embedded `docs/status/gpu-recipes.yaml` bytes; filtered
lists and `show` project their matched subset. Every row derives
`callable` only from the native registry; `scaffold` creates a new bounded
evidence workspace beneath an existing parent, never a copied implementation
authority. Install the
catalog and schema byte-for-byte under `share/pulp`, keep the release floor and
missing-member negative control current, and preserve unknown-input exit 2.
This stays in the existing CLI, GPU build, Three.js, trace, and routing skills;
do not add a duplicate generic GPU-probe skill.

The Catch2 native-recipe suite is portable unit/integration coverage: it emits a
loud SKIP when a real adapter is unavailable so GPU-less build lanes remain
usable. Fail-closed real-work acceptance belongs to the two EXCLUDE_FROM_ALL
native acceptance executables and the digest-bound
`gpu-probe-current-acceptance` receipt verifier, all of which reject
unavailable evidence. Do not add a compile-time "require work" switch to the
portable suite; that creates an unselected policy branch rather than a reachable
acceptance surface.

The public GPU tooling namespaces also carry an enforced Doxygen content
contract in `health_result.hpp` and `probe_result.hpp`: ownership/lifetime,
thread and real-time safety, determinism/units, and unavailable/error/result
semantics. `gpu_health` is installed; `gpu_probe` remains a documented
source-only build interface listed in
`docs/doxygen/installed-public-header-policy.json`. Update the namespace
contract and granular declaration docs when behavior changes. Do not install
the probe headers merely to satisfy Doxygen parity.

### Testing a doctor-gated behaviour: stub `gh`, or the test is vacuous

These checks query live GitHub state, so a test asserting "the command succeeds"
proves nothing on a machine where the credential happens to BE configured —
which is exactly the maintainer machine the test usually runs on. Stub `gh` on
`PATH` so the check deterministically reports the state you are testing. It needs
to answer two calls: `repo view` (the guard deciding whether the check runs at
all) and the `actions/secrets` probe. See
`test/test_cli_create_shellout.cpp`'s *"pulp create is not gated by
release-publishing credentials"*, and verify any such test FAILS with the
scoping removed before trusting it.

### `confirm_failure.sh` needs `--subject` for a shell-out CLI test

The CLI test binaries exec the built CLI rather than linking it:
`pulp-test-cli-timeline`, `pulp-test-cli-bake` and `pulp-test-cli-swap-pack` are
each compiled with `PULP_CLI_BIN="$<TARGET_FILE:pulp-cli>"` and link only
libraries, never the command sources. `cmd_*.cpp` files reach the test through
`pulp-cli` (output name `pulp-cpp`), a second executable.

`tools/scripts/confirm_failure.sh` guards its verdict by fingerprinting the
binary that must change when the edit lands and refusing to rule if it is
unchanged after the break. By default that is the first word of `--test`, which
for a shell-out suite is the harness, not the subject: a genuine break in a
`cmd_*.cpp` leaves it byte-identical and the script exits 2 INCONCLUSIVE — the
guard working correctly on the wrong artifact. Name the subject instead:

```bash
tools/scripts/confirm_failure.sh \
  --file tools/cli/cmd_bake.cpp --break "perl -0pi -e 's/.../.../'" \
  --build-dir build --target pulp-cli \
  --subject build/tools/cli/pulp-cpp \
  --test ./build/test/pulp-test-cli-bake
```

`--target` is what the loop rebuilds (`pulp-cli`, not the test target), and
`--subject` is what it fingerprints and deletes before each rebuild. That
deletion is load-bearing, not tidiness: `restore()` invalidates before it
rebuilds, and if the subject survived an INCONCLUSIVE exit it would sit there
built from *broken* source, the next run's baseline fingerprint would be the
contaminated artifact, the hash would not move when the source was broken, and
the loop would report a structural failure that reads as "the tool cannot
measure this" — the worst shape, because the agent stops trying. Proven on the
D5 lane (a bad baseline hash byte-identical to the broken build). The
selftest asserts the subject is gone after an INCONCLUSIVE run. An
INCONCLUSIVE without `--subject` now says which file it fingerprinted and points
here; it is not a coverage gap in the test and rerunning it will not change the
answer. Interpreted tests (`python3 …`, `bash …`) take `--no-build` instead.
Whether the driver also links the edited source is read from the build's link
graph (`ninja -t query`, or the Makefile generator's `link.txt`), never from
shared symbol names. Every word of `--test` that is a file in the build dir
is checked as a driver, so `--test` must name the test binary itself: a script,
a custom-command output, or `ctest` in front of it is INCONCLUSIVE. A header
edit is checked against ninja's dependency log and is INCONCLUSIVE in a
Makefile build, as is any build dir whose graph cannot be read.

### `pulp status` reads `.shipyard/config.toml` line by line, not as TOML

`read_opt_in_shipyard_targets()` (`tools/cli/cli_sdk.cpp`) reports a target as
opt-in only when `default = false` sits directly under `[targets.<name>]`. A
header with a second dot (`[targets.mac.changed_surface_selection]`) is a
sub-table and resets the scan; a `default` key there, or inside any other
table, is not the target's. The CLI has no TOML parser, so keep the check that
narrow rather than widening it to any `default` line. The shell-out assertion in
`test_cli_shellout_pr.cpp` reads the checkout's real config, so it moves with
`.shipyard/config.toml`: making `mac` default again fails that test on purpose.

### The Shipyard pin is a floor, checked in two CLIs

`pulp pr`'s Shipyard guard and `pulp status`'s `[pin mismatch]` both live
twice: in C++ (`shipyard_pin_accepts` in `tools/cli/cli_sdk.cpp`, used by
`cmd_pr.cpp` and `cmd_misc.cpp`) and in Rust (`pin_accepts` in
`experimental/pulp-rs/src/cmd/pr.rs`, used by `pr.rs` and `orchestrate.rs`).
Change the rule in both, with both tests (`pulp-test-cli-shipyard-pin` and
`the_pin_is_a_floor_within_its_major`). The rule: installed at or above the
pin within the same major passes; anything that does not parse as
`[v]MAJOR.MINOR.PATCH` must equal the pin exactly. An exact-equality check
breaks `pulp pr` on every host each time the fleet rolls out a release.

### A CLI shell-out suite's build edge lives in `tools/cli/CMakeLists.txt`

`add_subdirectory(test)` runs before `add_subdirectory(tools/cli)`, so a
`if(TARGET pulp-cli)` guard written in `test/cmake/*.cmake` is **false for every
line of that file** and silently never fires. For months no CLI shell-out suite
depended on the binary it drives; each self-skips with `SUCCEED("pulp binary not
built")` when the CLI is absent, so a stale or never-built `pulp-cpp` turned
the whole suite green. The edges are attached from the CLI side, after the
target exists: add a new shell-out suite to the `_cli_shellout_suite` list in
`tools/cli/CMakeLists.txt`, never to a guard in `test/cmake`. Check the result in
the generated graph, not the CMake text —
`grep "pulp-test-cli-<suite>.dir/all: tools/cli/CMakeFiles/pulp-cli.dir/all"
build/CMakeFiles/Makefile2` must print a line.

For a tool other than pulp-cli (pulp-import-design, a fixture), use
`pulp_test_spawns(<suite> <tool>)` from `tools/cmake/PulpTestData.cmake` next
to the suite; it defers the edge the same way, and configure fails when a
`$<TARGET_FILE:x>` definition has no edge. The MCP audio tool tests
(pulp-test-mcp-server, pulp-test-mcp-timeline-tools) are on the
`_cli_shellout_suite` list too: the MCP server runs the CLI it finds under a
project root's `build/tools/cli`, so those tests stage `PULP_CLI_BINARY`
there through `CliProjectRoot` (test/mcp_server_test_support.hpp) rather than
running whatever sits in the checkout's `build/`.

### `pulp-cli` force-loads Pulp's own UI archives

On macOS `pulp-cli` force-loads `pulp-view-core`, `pulp-design-import`,
`pulp-view-script` and `pulp-canvas` (with `pulp-runtime` and
`pulp-inspect-protocol`), because Apple ld scans an archive once and the CLI's
helper objects would otherwise be dropped. The list lives in
`tools/cli/cmake/PulpCliForceLoad.cmake`. Under `PULP_UI_FROM_VELLUM_IN_TREE`
the four UI names are Vellum's shared libraries, which a linker resolves whole,
so only `pulp-runtime` and `pulp-inspect-protocol` are force-loaded; a Pulp UI
archive that is still defined under the mode is refused rather than linked
beside Vellum's. `cmake-vellum-ui-in-tree-cli-force-load` holds the three
behaviours (mode off, mode on, mode on with a UI archive). The CLI itself still
does not compile in that mode: its design and validate commands include
`pulp/view` headers, and its `gpu` and `doctor` commands include the native GPU
probe headers, whose libraries the mode does not define (the CLI links them
only where they exist). The module lists it as `unbuilt`.

### CLI tests in the in-tree Vellum UI mode

`pulp-cli` builds in `PULP_UI_FROM_VELLUM_IN_TREE`, but without its design
commands and the native renderer probes: `pulp validate --screenshot` is
retired (exit 1, naming `vellum screenshot`), `pulp design` forwards to
`vellum design`, `pulp doctor gpu` runs the compute probe and forwards rendering
to `vellum diagnose-gpu` (exit 2 when unavailable), and `pulp gpu probe` has
nothing callable. A CLI test that drives one of those either expects the
refusal there (the shellout lifecycle suite's design case does, under
`PULP_TEST_CLI_DESIGN_FROM_VELLUM`: the live tool's "retired in this SDK"
refusal naming `vellum dev`, not the plain "unavailable" one) or is listed in
`integrations/pulp-vellum/cmake/PulpVellumUiInTreeTests.cmake` as pending on
the target that brings it back (`cli-gpu-probe-contract` waits on
`pulp-tool-gpu-probe-recipes`). Configure fails when that target builds and the
entry is still listed, so the test comes back with its target.

In that mode `pulp-cpp` loads a Vellum dylib: its GPU recipes link
`pulp::gpu-device`, which there is Vellum's provider library. The SDK install
keeps that library inside the bundled Vellum SDK
(`share/pulp/vellum-sdk/<version>/sdk/lib`), not in `lib/`, so `pulp-cli`
carries a second install rpath to that directory (`tools/cli/CMakeLists.txt`,
`tools/cmake/PulpVellumRuntime.cmake`). The CLI's own install script
(`tools/cli/cmake_install.cmake`, the CLI-only staging surface) also copies the
provider and the Vellum libraries it loads (found by following `otool -L`) to
that path when they are not already there; `cli-only-install-launches`
launches `pulp-cpp` from such a prefix. Keep the pinned Vellum version the CLI
compiles in (`_pulp_cli_vellum_version`, which `cli-vellum-forward` reads) apart
from any variable the install block sets.
Without it the installed CLI aborts at launch ("Library not loaded:
@rpath/libvellum-skia-dawn-provider-...dylib"), which the Vellum-mode installed
SDK lane sees as `cmake-graph-edge-probe-sdk-consumer` failing. Any other
installed executable that comes to link the device layer in that mode needs the
same rpath; `otool -L` over `bin/` and `libexec/` finds them.

### A shell-out test's data includes what the spawned CLI reads

A test selector reuses a test's result when none of its inputs changed, and
for a shell-out suite the inputs include every checkout file the spawned
`pulp-cpp` opens: the tool registry (`tools/packages/tool-registry.json`),
`.claude-plugin/plugin.json`, `tools/shipyard.toml`. Those sit under paths a
selector treats as non-build input (`tools/`, `docs/`, `.claude*`), so an
undeclared read there is a test the selector can wrongly skip. Declare them
next to the suite with `pulp_test_data(<suite> NO_DEFINE PATHS ...)`. A command
that walks the checkout (`pulp doctor`, `pulp status`, `pulp docs`) cannot be
described by a path list: declare its suite `pulp_test_data(<suite>
WHOLE_CHECKOUT)`, which is never skipped. `pulp-cli` itself carries
WHOLE_CHECKOUT because ctest runs `pulp-cpp` directly (`cli-doctor`,
`cli-status`, ...). A test target defined in `tools/cli/CMakeLists.txt` is
scanned like one under `test/` once ctest runs it, so a new one that reads the
checkout needs its declaration there, after the target. The nightly read
audit (`tools/ci/read_audit.py`) is what finds a read nobody declared.

### The C++ lease path is interactive unless told otherwise

`TartciAgentBuildLease::acquire` (`tools/cli/tartci_lease.cpp`; `pulp build
--watch/--validate`, `pulp dev`, `pulp loop`, local SDK install) treats every
build as `interactive` unless `PULP_BUILD_CLASS=background`: `qos()` is
`normal`, so `apply_agent_build_qos` never wraps it in `taskpolicy -b`, even on
a host whose role QoS is background. Against a class-aware tartci
(`TARTCI_GOVERNOR_SCHEMA` in `host-profile`) it requests
`TARTCI_INTERACTIVE_BUILD_JOBS` with `--class interactive --min-cores
--wait-secs` and `jobs()` becomes the granted `lease_size_cores`
(`parse_json_lease_cores`), never more than asked. Keep this in step with
`tools/ci/governed-build.sh`; `test/test_cli_tartci_lease.cpp` pins both
classes against a fake class-aware tartci.

The checkout and development SDK installers (`tools/cli/cli_sdk.cpp` and
`tools/cli/local_sdk_install.cpp`) must call `run_governed_cmake_build` for
their install targets. Pass their existing spinner label and lease-error
prefix through the helper so user-facing diagnostics remain stable while
lease, QoS, watchdog, lock, and bounded-parallelism policy stays centralized.

Copyable build recipes a command prints for the user (`pulp import emit`'s
"Build it" step) may name `tools/ci/governed-build.sh` only by the absolute
path of a checkout the CLI actually found, and only if that file exists. An
installed CLI has no checkout and ships no wrapper, so a relative
`tools/ci/governed-build.sh` there is a path that does not exist; print a
plain `cmake --build <dir>` instead. `test/test_cli_import_emit.cpp` copies the
built CLI out of the checkout to pin the installed form.

### Build-shaped commands consult the focused-build selector

`pulp build`, `pulp dev`, `pulp loop`, `pulp test`, and `pulp-cpp build --watch`
default to building/testing only what the working diff affects. One projection
serves both binaries: `project_working_diff()` in
`tools/scripts/changed_surface_inventory.py` (the Shipyard changed-surface
module, extended with the build-target projection so there is one codemodel
reader, one ctest loader, and one gate corpus filter), driven by the thin CLI
`tools/scripts/affected_targets.py` (surfaced as `pulp affected`), which writes
`selection.json` / `targets.txt` / `tests.txt` / `banner.txt` into
`<build>/.pulp/affected/`; the Rust side reads them through
`experimental/pulp-rs/src/cmd/affected.rs` (`build_enabled`, `select`,
`tests_file`), the C++ delegate through `tools/cli/focused_build.{hpp,cpp}`
(`focused_build_applicable`, `select_affected`, `focused_build_command`), and
`WatchOptions::focus` makes the shared `watch_loop` re-select before every
rebuild. Keep the two sides in step:

- A flag that must bypass focus (`--all`, `--target`, `--install`,
  `--validate`, a ctest filter) has to be recognised on BOTH parsers, because
  `pulp build --watch` / `pulp dev` delegate the raw tail to `pulp-cpp`.
- The selector needs the CMake file-API reply. Both sides write the stateless
  `codemodel-v2` query and configure once when the reply is missing; a new
  build-dir layout (e.g. `--trace` → `build-trace/`) must pass its real build
  dir to `select`, not `proj.build_dir`.
- Catch2 test names carry no executable prefix, so test selection is literal
  names via `ctest --tests-from-file`, never a regex built from target names.
- Tests: `tools/scripts/test_affected_targets.py` (synthetic codemodel, ctest
  `affected-targets-selftest`) covers the rules; the Rust `orchestrate::tests`
  focused-vs-`--all` cases assert the spawned `cmake`/`ctest` argv. Because the
  projection shares `changed_surface_inventory.py` with Shipyard's exact-head
  plan, also run `test_changed_surface_policy.py` and
  `test_run_changed_surface_tests.py` after touching it, and never change the
  `EXCLUDED_*` filter constants from the projection side: the bounded run's
  base comparison and the authoritative suite both read them.

### Vellum resolution belongs to configure, not to the CLI

`pulp build`, `pulp dev` and `pulp loop` pass no Vellum flags. Whether Vellum is
needed, which release (`PULP_VELLUM`), and the opt-out (`PULP_UI=none`) are
decided by `tools/cmake/PulpVellumResolve.cmake`, which reads `-D`, then the
environment, then the project's `pulp.toml`. The CLIs reach it only through the
inherited environment, so a CLI change that scrubs the configure environment, or
adds a default `-DPULP_UI=`, silently changes which Vellum a build gets. Keep
both CLIs out of it and let a raw `cmake` configure behave the same as
`pulp build`; `tools/scripts/test_vellum_resolve.py` covers the configure side.

### `pulp ship` artifact guards share one scanner

`tools/cli/sdk_distribution_guard.cpp` walks an artifact once per guard through
`first_offending_file()`: the dev-shared runtime and the editor-automation test
seam are two predicates over the same walk, which fails closed (the artifact
itself is the offender) on an unreadable path, a symlink cycle or a tree deeper
than 64. Add a new "never distribute" check as another predicate there rather
than a second walker, and refuse it in `cmd_ship.cpp` beside the existing ones.

### The dev-shared link mode is chosen per command, in both CLIs

`PULP_DEV_SHARED_UI` (see `docs/guides/build.md`) is a property of the build
dir, but each command decides it: `pulp dev` / `pulp loop` want it on for an
SDK project on macOS (`--no-dev-shared` opts out; the source checkout stays
static because its tests inspect example and fixture modules as they ship), `pulp build` wants it off unless `--dev-shared`,
and a non-empty `PULP_DEV_SHARED_UI` environment value overrides every command.
A cache that disagrees is reconfigured with one `-DPULP_DEV_SHARED_UI=` flag;
the option only changes link lines, so switching relinks and never recompiles.

- The rule is `dev_shared_ui_wanted` + `dev_shared_ui_change` in
  `tools/cli/configure_defaults.hpp` and the same-named functions in
  `experimental/pulp-rs/src/cmd/orchestrate.rs`. Change both together.
- `BuildPlan::ensure_configured` (dev/loop) reconfigures an existing dir in place
  and passes `--dev-shared` to the `cmd_build` bootstrap; without that flag the
  bootstrap would configure static links and the loop would reconfigure again.
- `--dev-shared` must be consumed by both build parsers and forwarded by
  `build_delegate_argv`, or it reaches `cmake --build` as an unknown flag.
- Tests: the `[dev-shared]` cases in `test/test_cli_configure_defaults.cpp`
  (pure rule plus `pulp-cpp build` shell-outs against a fake `cmake`) and the
  `dev_shared` cases in `orchestrate::tests`.

### A tartci capacity denial retries for the agent floor; its QoS is mandatory

`TartciAgentBuildLease::acquire` (`tools/cli/tartci_lease.cpp`) answers a
`leases acquire` exit 75 for a **background-class** build
(`PULP_BUILD_CLASS=background`) by retrying the same request with
`--allow-floor`. An interactive build (the default) never takes the floor: it
runs at normal QoS because someone is waiting on it. A
host whose fleet profile sets `agent_floor_cores` grants a smaller lease that no
other lease pays for; the lease then reports `floor()`, the granted size as
`jobs()`, and the granted `qos()` (`utility` or `background`, per the host's
`agent_floor_qos`). Every build call site passes `lease.floor()` as the
`required` argument of `apply_agent_build_qos`, so a floor build runs under
`taskpolicy -c utility` / `-b` even with `PULP_TARTCI_TASKPOLICY=0`: the QoS is
the condition of the grant, not a preference. A new build-shaped command must
do the same, or it will run a floor grant at default QoS and take CPU the host
never agreed to give. A grant larger than the request, or one without a
`lease_size_cores`, is released and treated as the original denial.

### The browser-capture runtime file list is duplicated across both CLIs

`tools/cli/upgrade_install.hpp` (`browser_capture_runtime_files`) and the Rust
`experimental/pulp-rs/src/install_import_design.rs`
(`BROWSER_CAPTURE_RUNTIME_FILES`) each pin the browser-capture modules an
upgrade installs, and their tests compare against
`tools/import-design/browser_capture/runtime_manifest.txt`. A module added to
the manifest alone passes a source build and fails both upgrade tests; the
release `common_cli_members` in `tools/scripts/release_product_matrix.json`
needs it too. Update all four together. A module missing from the manifest
does not show up as a missing file. The built `pulp-import-design` runs its
staged `browser_capture-v1/` copy, the capability probe hits
`ERR_MODULE_NOT_FOUND`, and discovery reports that the system Chrome "does not
provide the required headless/CDP capture capabilities".

### A `pulp create` flag lands in both CLIs and in the template checks

`pulp create` parses its flags twice: in `tools/cli/cmd_create.cpp` and in the
Rust `experimental/pulp-rs/src/cmd/create.rs`. A flag added to one only works
from that binary. A flag that writes into the generated project through a
template placeholder (for example `{{UI_LINE}}` for `--ui`, which becomes `NO_EDITOR` or `UI <Name>_VellumEditor`) also needs the
placeholder in `tools/scripts/verify_create_templates.py` and in
`test/cmake/create_template_tests.cmake`'s expansion list. Otherwise the
template check fails on an unknown placeholder, or a generated project carries
the literal `{{...}}`. Prove the generated project still configures in
`test/test_cli_create_shellout.cpp`. Its SDK is a stub whose `pulp_add_plugin`
creates no targets, so link-graph assertions there are vacuous; a link-closure
proof belongs in an in-tree fixture that calls the real `pulp_add_plugin` (see
`test/fixtures/no_editor_link_floor`).

### Unpack with the platform tar helper

Git Bash on Windows puts GNU tar first on `PATH`. GNU tar treats
`C:\x.tar.gz` as a remote path. In C++, pass `pulp::cli::tar_executable()`
from `tools/cli/tar_program.hpp` to the process API with arguments from
`pulp::cli::tar_extract_arguments()`. In Rust, use `install::tar_program()`.
These helpers select `System32\tar.exe` when available on Windows and `tar`
elsewhere. `chrome_for_testing.rs` still runs a bare `tar`.

### `pulp graph` is split across `tools/cli/cmd_graph*.cpp`

`cmd_graph.cpp` is the dispatcher, the single-document handlers (inspect,
explain, validate, fmt, canonicalize, save) and the code names, JSON error
envelope and bounded document reader every subcommand shares. `probe` lives in
`cmd_graph_probe.cpp`, `render` and `report` in `cmd_graph_render.cpp` and
`diff` in `cmd_graph_diff.cpp`; the private `cmd_graph_internal.hpp` declares
what crosses between them. Each new source is one more translation unit that
reaches the host headers, so the header fan-out guard asks for a
`Fanout-Grow:` trailer; fold a small helper into an existing file instead of
adding a source for it. A new graph source file must be added to the
`pulp-cli` source list in `tools/cli/CMakeLists.txt` and to the file list that
`every CLI graph code the source emits is documented` in
`test/test_cli_graph_code_parity.cpp` scans; that test finds emitted codes by
the literal `fail("code"` and `json_error("code"` spellings, so keep refusal
codes as string literals at the call site rather than behind a helper that
takes the code from a variable.

### `pulp graph probe` refusals must name the cause and the fix

Every `EdgeProbeStatus` refusal from `pulp graph probe` maps, in
`probe_refusal()` in `tools/cli/cmd_graph_probe.cpp`, to the enum spelling as `code`
plus a `message` that says what is wrong and what to change. One generic
"cannot attach" string for every refusal left an agent with no next step. When
the host adds an `EdgeProbeStatus` value, add its message there; the switch has
no `default`, so the compiler flags the gap. Keep the hints truthful: `pulp graph
inspect --json` prints only node/connection counts, so point at the graph
file's `connections` array rather than at `inspect`, and `--plan` is emitted
only after a successful attach, so it cannot help with a refusal. The offline
probe admits only built-in input/output/gain/MIDI nodes, so `--edge-kind
control` can never find an automation edge and always refuses `MissingEdge`;
its message says control probes are C++ API only. The MCP `pulp_graph probe`
runs the sibling CLI, so these messages reach MCP unchanged. The shell-out test
is `pulp graph probe refusals name the cause and the fix` in
`test/test_cli_shellout.cpp`.

### MCP tools that shell to a binary return typed errors

A tool that runs another program must not return an empty or plausible result
when that program is missing or fails. `tools/mcp/mcp_command.hpp` is the one
place that decides this: `run_text_tool` checks the binary exists, runs it with
stderr merged, and turns exit 127 into `binary-missing`, any other non-zero exit
into `command-failed`, and a run that never started into `command-not-run`.
Each is `isError:true` with the command's output first in `content` and
`{ok:false,error:{code,exit_code,binary,...}}` in `structuredContent`. Never
call `exec()` from a tool handler: it drops the exit status whenever the command
printed anything, and the old `pulp_screenshot` demo path paired it with
`2>/dev/null`, so a missing `pulp-screenshot` came back as an image with empty
data. That path now runs through `ChildProcess` with stdout and stderr kept
apart, because stdout is the base64 image. `pulp-screenshot` is not built when
Pulp's UI comes from Vellum, so its `binary-missing` hint names the `bundle`
form. Coverage: `MCP CLI-backed tools return typed errors for a missing or
failing CLI` and the two `pulp_screenshot without a bundle` cases in
`test/test_mcp_server.cpp`.

### MCP screenshot tools where the UI comes from Vellum

`pulp-mcp-core` is compiled with `PULP_MCP_UI_FROM_VELLUM` set from
`PULP_UI_FROM_VELLUM_IN_TREE`, read through `ui_from_vellum()`
(`tools/mcp/mcp_tools_internal.hpp`; tests flip it with
`configure_ui_from_vellum_for_testing`). In that build `pulp_screenshot` with no
`bundle` renders the built-in demo bundle on `vellum-app-host` instead of
running `pulp-screenshot`, and refuses `theme`, `width` and `height` rather than
dropping them. Explicit `script` calls use the selected project's
`pulp-screenshot` when present; otherwise they return `capability-unavailable`
with `replacement` and optional `tracking` fields (`capability_unavailable_result`
in `tools/mcp/mcp_command.hpp`). `pulp_validate screenshot=true` and
`pulp_kit_verify execute_screenshots=true` delegate capability decisions to the
selected project's CLI and retain its failures. Registered
control operations still go through the broker so a separately built target
can serve them even when this client uses Vellum. If the selected target
reports `not_built`, the broker denies an absent capability with
`capability-unavailable`, or a trace alias reports `tracing_unavailable`, the MCP
result adds Vellum replacement guidance and the relevant tracking issue while
preserving broker receipt data; unknown `pulp_control_` names retain the normal
unknown-tool response. Opaque admission, permission and session failures keep
their original errors: the broker/client boundary does not distinguish missing
capabilities from consent, authentication and connection failures there, so the
MCP client cannot safely infer a replacement. When Vellum ships a replacement,
update that guidance.

### MCP `pulp_graph diff` is the CLI diff, not a second comparison

`handle_graph_diff` in `tools/mcp/mcp_tools.cpp` runs the matched sibling
`pulp-cpp graph diff BEFORE AFTER --json` through `ChildProcess` (no shell,
30 s deadline, 2 MiB output cap) and returns its text unchanged. The operation
takes `before` and `after`, never `path`, and refuses probe-only options. A
comparison that finds differences exits 0 and is NOT `isError`; only a CLI
refusal (exit 1 or 2) or a failed process is. Keep the CLI's default exit
contract: a diff-style exit code, if ever wanted, must be opt-in. Parity
(equality, semantic and layout-only change, side attribution, missing,
oversized and malformed inputs, no input modified) is asserted against the
real binaries in `test/test_graph_patch_tools.py`; argv forwarding and error
mapping are in `MCP graph diff delegates to the matched CLI` in
`test/test_mcp_server.cpp`.

Every `GraphDocumentDiff` list must reach both output forms. A list the CLI
does not print is a change `pulp graph diff` reports as equal-looking text
while `equal` is false: when a field is added to the diff (for example
`event_connections_added`, `_removed`, `_changed`), add it to the `--json`
object and the text lines in `cmd_graph_diff.cpp`, and to `docs/reference/cli.md`.

### `pulp graph render` must be driven by its input and report its level

`render_graph()` in `tools/cli/cmd_graph_render.cpp` decodes `--input` through the
same bounded `read_audio_file` admission probe that `graph probe` uses and
passes it as `OfflineSignalGraphOptions::input`. `OfflineSignalGraphHost`
zero-pads a missing input, so a render that forgets the input view (or ignores
an unknown flag such as a misspelled `--input`) still exits 0 and writes a
valid, silent WAV; that shipped once and an authoring trial read it as a
working graph. Three guards keep it visible: an `audio_in` graph without
`--input` refuses with `missing_input`, unknown or repeated render options
refuse with `invalid_option` before the graph is loaded, and the JSON reports
`peak` over all output channels. The prepare config, frame count and output
WAV rate all follow the input file; do not reintroduce a fixed 48 kHz. The MCP
`pulp_graph render` forwards `input` (never `--output`). The shell-out test
`pulp graph render drives audio_in from --input and refuses silent renders`
checks every output sample, so a size-only WAV check is not enough.

### `pulp graph` rewrites must not drop what the plain writer cannot express

`save`, `fmt` and `canonicalize` in `tools/cli/cmd_graph.cpp` rewrite a
`.pulpgraph`. `GraphSerializer::to_file` writes `to_json`, which has no
saved-identity envelope and no `subgraphs` records, so routing an envelope
document through `from_file` + `to_file` exits 0 while destroying the only
input `pulp graph diff` accepts. The rewrite path detects the envelope,
restores through `from_saved_document` and writes `to_saved_file`; records that
need authoring templates are refused (`subgraph_records_unsupported`) rather
than stripped. A new rewrite mode needs the same check, and its shell-out test
must diff the CLI's own output, not a file the C++ API wrote: the diff tests
once passed while no CLI command could produce a diff input.

### UI commands that moved to Vellum forward or name the Vellum spelling

`pulp ui` runs `tools/ui-build/ui_build.py` only when the checkout carries it;
otherwise `forward_to_vellum()` (`cli_delegate.cpp`) passes the arguments and
exit status to `vellum ui`. The Vellum CLI is `$PULP_VELLUM_CLI` when set, else
the Vellum an installed SDK carries:
`<prefix>/share/pulp/vellum-sdk/<pin>/vellum_cli.py`, run by `python3` with
`VELLUM_SDK_ROOT` set to that directory, the way Vellum's own launcher runs it.
`<prefix>` comes from the real path of the running `pulp-cpp`, and `<pin>` is
pulp.lock's version compiled in as `PULP_VELLUM_PINNED_VERSION`
(`tools/cli/cmake/PulpCliVellumPin.cmake`, which any target compiling
`cli_delegate.cpp` must call). Only that exact directory counts, never another
staged version, and only when the directory is its own real path and
`vellum_cli.py` resolves directly inside it, so a symlink cannot point the CLI
at a script elsewhere. `vellum` on PATH comes last and runs only when its
`--version` is the pin: an older one there used to win and fail with an unknown
command. When nothing resolves, or PATH holds another version (the message names
both), the command exits 2 and prints the
`gh release download` plus `install.sh --version <pin>` lines for the pinned
Vellum. Never fall back to a silent success.

A CLI in a build tree has no bundled SDK, so a build with
`PULP_UI_FROM_VELLUM_IN_TREE` writes `tools/cli/vellum-sdk-root` naming the SDK
it links, and `build_tree_vellum_sdk_root()` reads it after the bundle and
before PATH. The file is never
installed. In that mode `pulp design-debug` and `pulp export-tokens` forward
too. `forward_design_debug()` sets `VELLUM_DESIGN_DEBUG`, because the pinned Vellum
looks for the tool in `<root>/bin` and installs it in `<root>/sdk/bin`, and
passes Pulp's design-tool script, which Vellum's SDK does not carry. The
`cli-vellum-design-forward` ctest covers both.

`pulp import-design` without a project keeps the legacy file grammar.
When `find_build_binary()` finds no
`pulp-import-design`, it exits 2 and prints the `vellum import` spelling
(`import_design_moved.cpp`) without running anything. Vellum imports into a
Vellum project with its own grammar, so translating flags would hide that the
output contract changed. Keep both forwarders free of view, canvas, render and
design-import headers so the CLI can stop linking those targets.

The `cli-vellum-forward` ctest copies `pulp-cpp` outside the build tree, so the
sibling importer is not found, and runs it against a stub `vellum` that records
its argv. It then lays the copy out as an installed SDK with a stub
`vellum_cli.py` and, with `PATH=/usr/bin:/bin`, checks that the bundle is
reached and beats an old `vellum` on PATH, that `$PULP_VELLUM_CLI` still wins,
that without the bundle PATH is used only at the pinned version, that a symlinked script,
a symlinked pin directory or another version is refused, and (the negative
control) that with no bundle the install command is printed with exit 2.

With `PULP_UI_FROM_VELLUM_IN_TREE`, `pulp-cpp` builds without Pulp's view or 2D
renderer, so it links neither `pulp::view` nor `pulp::render` (the Vellum-backed
names would make it load Vellum's shared libraries for no command). Four
command paths need what the mode leaves out. Each handles it rather than
failing to compile or linking around it; all but `pulp doctor gpu` and
`pulp design`'s forwarded verbs say so and exit 2:
- `pulp gpu probe`'s renderer recipes (`renderer3d.hardcoded-cube.v1`,
  `threejs.multi-pass.v1`) (`PULP_CLI_NATIVE_GPU_PROBES=0`, set when
  `pulp::tool-gpu-probe-recipes` is not defined). Their refusal names the
  Vellum issue that tracks their coverage. The compute and STFT recipes live in
  `pulp::tool-gpu-compute-recipes` (`tools/cli/gpu_probe/src/compute_recipes.cpp`),
  which links only the GPU device layer and GPU audio, so they still run in the
  mode; `PULP_CLI_COMPUTE_GPU_PROBES=0` only when the GPU is off. Helpers both
  recipe files share are in `src/recipe_support.hpp`. `pulp gpu recipes` lists
  the catalog either way.
- `pulp doctor gpu` (`PULP_CLI_GPU_HEALTH_PROBES=0`) is not refused: the
  compute probe and the check itself live in `pulp::tool-gpu-health-compute`
  (`gpu_health/src/health_check.cpp`, device layer only), so the mode runs
  `run_compute_health_check()` and forwards rendering health to
  `vellum diagnose-gpu` with `forward_to_vellum(..., stdout_to_stderr)` under
  `--json`. Keep the renderer probes required there: `validate()` passes a
  result only on render, readback and content proof, so a compute-only `pass`
  is invalid; the exit status instead combines `compute_probe_verdict()` with
  Vellum's status through `vellum_mode_doctor_exit()` (unit-tested in
  `test/test_gpu_health_result.cpp`), so a Vellum failure or an unavailable
  Vellum probe never reads as healthy;
  `PULP_CLI_GPU_HEALTH_COMPUTE=0` only when the GPU is off. A compute failure
  remains exit 1 even when Vellum reports rendering unavailable; otherwise an
  unavailable Vellum probe keeps the combined exit at 2.
- `pulp design`, which builds no design import in the mode: its offline verbs
  forward to `vellum design` (`PULP_CLI_DESIGN_FROM_VELLUM`; `lint`/`diff`
  become `md-lint`/`md-diff`), and the live tool exits 2 naming `vellum dev`.
- `pulp validate --screenshot` (`PULP_CLI_VIEW_CAPTURE=0`), which counts as a
  failed check and names `vellum screenshot --bundle B --output editor.png`.

A configure the CLI runs either names the UI or follows the platform's default
on purpose. `pulp build`, `pulp dev`, `pulp loop`, an in-tree `pulp create`,
`setup.sh` and `tools/scripts/setup.sh` follow it: they build the developer's
tree. `pulp ship` carries the UI over from the build directory's cache. These
name `-DPULP_UI_FROM_VELLUM_IN_TREE=OFF` because what they build needs Pulp's own
UI: the checkout SDK (`ensure_checkout_sdk`), the `forge-dev` and `trace` SDK
profiles, and `pulp design`, which uses `build/` only when that already has
Pulp's own UI and otherwise makes `build-design/`. A new configure of a Pulp
checkout needs the same choice.

The macros are only defined when 0, and each source defaults it to 1, so the
default build's compile lines do not change. `cmake-vellum-ui-in-tree-real`
builds `pulp-cli` in the mode, checks `otool -L` for no Vellum library, and runs
those commands.

## Adding a CLI Command — Full Checklist

### 1. Implement in CLI source
- [ ] Create `tools/cli/cmd_<name>.cpp` with `int cmd_<name>(const std::vector<std::string>& args)`
- [ ] Add declaration to `tools/cli/cli_common.hpp` in the command forward declarations section
- [ ] Add entry to the command table in `tools/cli/pulp_cli.cpp` (Command, ScriptCommand, or BinaryCommand)
- [ ] Update `tools/cli/CMakeLists.txt` to compile the new file

For Rust-native commands, the source of truth is
`experimental/pulp-rs/src/main.rs`'s `enum Command` plus the matching
`experimental/pulp-rs/src/cmd/<name>.rs` implementation. Add the command to
`experimental/pulp-rs/src/help.rs` too; the installed Rust binary's help banner
is user-facing even when there is no C++ table entry.

Rust command names beginning with `__` are reserved for installed-product
plumbing such as installer reconciliation. Intercept them before public clap
dispatch instead of adding them to `enum Command`; that keeps them out of help,
the public command manifest, slash commands, CLI/MCP parity, and Vellum's
tooling inventory. Pin their private argument parser and installer invocation
with focused tests; do not baseline an internal verb as a user-facing command.

#### Where a new helper declaration goes

`cli_common.hpp` is split along the implementation seam — each header carries
the declarations for one sibling `.cpp`. Put a new helper's declaration in the
header that matches the `.cpp` you implement it in:

| Header | Implementation | Owns |
|--------|----------------|------|
| `cli_common.hpp` | `cli_common.cpp` | Command forward decls, repo/build-dir discovery, build + validator helpers, interactive prompts |
| `cli_sdk.hpp` | `cli_sdk.cpp` | SDK resolution, `pulp.toml` / user-config reads and writes, PR-workflow selection, version banners |
| `cli_doctor.hpp` | `cli_doctor_helpers.cpp` | `DoctorCheck` and the `run_doctor_*` probes |
| `cli_fs_util.hpp` | `cli_fs_util.cpp` | Filesystem/archive-safety helpers, in `namespace pulp::cli::fsutil` |

Two things about this that are easy to get wrong:

- **The split is enforced by discipline only.** `cli_common.hpp` includes
  `cli_doctor.hpp` and `cli_sdk.hpp`, so every command file that includes
  `cli_common.hpp` still sees the whole API and nothing fails when you park a
  new SDK or doctor decl back in `cli_common.hpp`. It compiles, and
  `cli_common.hpp` quietly regrows into the grab-bag the split undid. Check
  which `.cpp` your definition lives in and declare it in that `.cpp`'s header.
- **`cli_fs_util.hpp` is deliberately NOT included by `cli_common.hpp`.** It is
  namespaced and included directly (`kit_commands.cpp` includes it without
  `cli_common.hpp` at all), which keeps archive handling off the `cli_common`
  dep chain. Don't "simplify" by adding it to the `cli_common.hpp` include
  block.

#### `path_is_within` exists twice, with different semantics

There are two same-signature `path_is_within` functions, and they do not agree:

- `::path_is_within` (`cli_common.{hpp,cpp}`, used by `cmd_create.cpp`) calls
  `fs::absolute()` on both arguments first, so a relative path is resolved
  against the process CWD.
- `pulp::cli::fsutil::path_is_within` (`cli_fs_util.{hpp,cpp}`, used by
  `kit_commands.cpp`) is **purely lexical** — no `fs::absolute`. The caller owns
  resolution and must pass both arguments in the same frame of reference; a
  relative/absolute pair shares no prefix and always answers "not within".

They look like an obvious duplicate to collapse. Collapsing them by pointing the
`cli_common` callers at the `fsutil` one silently drops the absolute-ising step
and changes the answer for any relative input — a containment check that quietly
starts answering a different question. If they are ever merged, the
`fs::absolute()` has to move out into the `cmd_create.cpp` call sites, not
disappear. The `fsutil` contract (including the lexical-normalization caveat
that a symlink inside the root still reads as "within") is pinned in the header
comments and covered by the `[fs-safety]` cases in
`test/test_cli_kit_commands.cpp` — update both sides when changing it.

#### `#ifdef _WIN32` CLI code is compiled only by the release legs

Every required gate is Clang on macOS, so nothing a PR runs compiles a
`#ifdef _WIN32` block in `tools/cli/`. A Windows-only mistake there stays green
through merge and surfaces only when `release-cli.yml`'s `CLI windows-x64` /
`CLI windows-arm64` legs build the tag — and the `release` job is gated on every
leg, so one MSVC error publishes nothing for that tag and every tag after it
until a fix lands (a tag's own source is what gets built; a fix on `main` cannot
rescue an already-cut tag). The concrete case: a refactor that extracted
`kit_profile_verification.cpp` carried two `_WIN32`
`shell_quote_local(const fs::path&)` definitions — one in the anonymous
namespace, one in `pulp::cli::kit` — and MSVC rejected the call site as
ambiguous (C2668). When moving or extracting helpers, grep the destination TU
for an existing definition inside *both* branches of every platform `#ifdef`,
and keep the cmd.exe-correct quoting (double quotes) on the Windows side.

### 2. Update the CLI commands manifest
- [ ] Add entry to `docs/status/cli-commands.yaml` with:
  - `name`, `status` (use status vocabulary: stable/usable/experimental), `summary`
  - `args` with name, kind (positional/option/flag/passthrough), description
  - `subcommands` if applicable

**Quote any `summary`/`description` containing `: ` — the manifest must stay
valid YAML.** A bare `description: Manifest kind: source, ui-kit, or template`
is a YAML syntax error (so is a `"`-opened scalar with no closing quote), and it
will not be caught by review: for years the file was checked only by `grep`
(`tools/check-docs.sh`) and by a C++ CLI that never reads it, so six such
scalars accumulated and `yaml.safe_load` failed on the file outright — while
every gate stayed green. `tools/scripts/tools_registry_check.py` now parses it
to resolve `pulp ...` invocations in `docs/status/tools.yaml`, so a broken
scalar fails that check. Verify with:

```bash
python3 -c "import yaml; yaml.safe_load(open('docs/status/cli-commands.yaml')); print('OK')"
```

`::` is the same trap: a plain scalar such as `github (::warning:: annotations)`
fails to parse, and `tools/scripts/pulp_tooling_disposition.py` reports it as
"cannot parse cli-commands.yaml", not as your entry.

A new command (a script command too) is also a new Vellum tooling surface:
`python3 tools/scripts/pulp_tooling_disposition.py --write` adds it to
`docs/status/pulp-tooling-disposition.json` as `UNCLASSIFIED`, which fails the
check until you set its disposition by hand (`pulp-owned` for a Pulp-only
workflow). Editing `cli-commands.yaml` also touches the
`design-output-and-packaging` Vellum watch family, so the push needs a watch
event (`python3 tools/scripts/vellum_watch_preflight.py --write-event
--rationale "..."`, then commit it).

### 3. Decide: does this need a slash command?

**Create a slash command** (`.claude/commands/<name>.md`) if:
- The command is user-facing and interactive (not plumbing)
- An agent would benefit from a `/name` shortcut
- The command has a natural "ask the user then run" pattern

**Skip a slash command** if:
- It's a low-level plumbing command (e.g., `cache clean`)
- It's adequately covered by an existing skill
- It's a subcommand of something already covered

**Commands that intentionally don't have slash commands:**
audio, cache, clean, export-tokens, ci-local, design-debug, harness, help, identity, macos, overflow, projects, project, tool, tweaks

`project`, `tool`, and `tweaks` intentionally stay slashless: `project`
is a per-project SDK pin helper, `tool` is registry/install plumbing
for optional developer tools and importer add-ons, and `tweaks` is a
local `pulp-tweaks.json` drift diagnostic that mirrors the inspector
drawer. `identity` is an audit/review helper whose lockfile diff should stay
explicit in the terminal and commit. Agents call these CLIs directly. Keep this classification in
sync with `tools/scripts/cli_sync_check.py` and
`tools/scripts/cli_mcp_parity_baseline.json`.

**Commands that DO have slash commands** (list for cross-reference, not exhaustive — `ls .claude/commands/` is authoritative):
build, test, run, validate, ship, version, doctor, gpu, create, docs, status, design, import-design, inspect, control, pr, ci, ci-host, upgrade, prototype-loop, motion, trace, seq, audio-harness, audio-inspect, audio-compare

`/seq` is the agent workflow for the top-level `pulp seq` timeline command. It
wraps schema discovery, validate, explain, typed-command apply, import, and
consent-gated export. Keep its examples aligned with `cmd_seq.cpp`, the `seq`
entry in `docs/status/cli-commands.yaml`, `docs/reference/cli.md#seq`, and the
timeline skill. The export workflow must plan first and may pass only repeated
exact `--accept-loss <concept-id>` values when publishing; outputless `--plan`
rejects both `--out` and `--accept-loss`, while publishing requires `--out`.
Never document a force, wildcard, or accept-all shortcut. `seq` therefore must not return to
`SKIP_SLASH_COMMANDS` in `cli_sync_check.py`.

`audio-harness` is a workflow slash command (wraps the audio observability harness `ctest` targets + the `audio-harness` skill) — it is NOT a `pulp` CLI subcommand. Note the distinction from the `pulp audio` CLI: that command owns the model/bundle tooling (model/excerpt-find/read-bundle), the offline `pulp audio validate <verb>` harness CLI (summarize/doctor/compare/assert, `tools/cli/cmd_audio_validate.cpp`, over captured WAVs / `audio-run/` bundles — no live plugin), AND `pulp audio render` (`tools/cli/cmd_audio_render.cpp` driver + `cmd_audio_render_parse.cpp` pure parser + the header-only `cmd_audio_render_step.hpp` block stepper), which DOES load a plugin: it renders an explicit `--plugin <bundle>` offline through `pulp::host::PluginSlot` and emits a WAV + the same metrics manifest the `validate` verbs read. Three `render` gotchas: `--param <id>=<value>` is the **PLAIN** parameter domain (native min..max, NOT normalized `[0,1]` — the `PluginSlot::set_parameter` arg name `normalized_value` is a misnomer; every loader treats it as plain); `--param @frame` is **sample-accurate** — the per-block queue the stepper builds is forwarded straight to `PluginSlot::process` (all four loaders apply `param_events` at the sample offset; LV2 block-rate by its control-port nature) and the driver does NOT also call `set_parameter` (that double-applies); and the stepper is a deliberate callback-driven parallel to `OfflineRenderHost::render` (PluginSlot has no `ProcessContext`, so it can't reuse the core renderer) guarded by a block-partition-invariance test. `pulp audio` intentionally has no slash command of its own; the `/audio-harness` command documents the `validate` and `render` verbs. Keep the live boundary in sync with the `audio-harness` skill: live Audio Inspector use is landed under `/audio-inspect` / `pulp run --audio-inspector`, and live capture-to-WAV is landed in two modes — `pulp run --audio-capture-wav` (earliest-window int16 dump — good for `validate summarize`/`assert`) and `pulp run --audio-capture-rolling` (last-N via `RollingAudioCaptureBuffer` — the steady-state window `doctor`/`compare` want — float by default, or int24 via `--audio-capture-rolling-format int24`). When adding a `run` capture flag, mirror slice A/A2's surfaces: `cmd_run.hpp`/`cmd_run_parse.cpp`/`cmd_run.cpp`, the standalone `detail/standalone_audio_capture_*` writer + `standalone_environment.hpp` env+predicate, `docs/status/cli-commands.yaml` (under `run`), `docs/reference/cli.md#run`, and both the `audio-harness` and this skill. When adding a `validate` or `render` flag, update the matching `cmd_audio_*.cpp`, `docs/status/cli-commands.yaml` (nested under `audio`), `docs/reference/cli.md#audio`, and both skills. WAV writing is `write_wav_file(path, data, WavBitDepth)` — `Int16` (default overload), `Int24`, or `Float32`. `pulp audio render` is also exposed as the `pulp_audio_render` MCP tool (`tools/mcp/mcp_tools.cpp` handler + `pulp_mcp.cpp` tools_list/dispatch + `test/test_mcp_server.cpp` membership/required-arg coverage + the `docs/guides/claude-code-plugin.md` tool table); it takes a single `param`/`midi` token (the hand-rolled MCP JSON has no array extractor), returns the metrics JSON, and defaults `--out` to a temp WAV. When adding a render flag worth exposing, mirror it there too.

The A1 audio dispatch table is a seam only: leave the legacy handlers in place until their named extraction slice. Before declaring a dispatch refactor byte-stable, run every existing public audio verb plus an unknown-command control through both the base and candidate executables and compare raw stdout, raw stderr, and numeric exit code; source-only table string checks do not establish parity.

`pulp ship swap-pack` signs a hot-reload UX bundle (`tools/cli/cmd_ship.cpp`). It is the
only `ship` subcommand that does NOT require a configured `build/` dir (it signs an
explicit `--bundle`, gated out of the build-dir check by `sub != "swap-pack"`). It
reuses the header-only reload building blocks — `build_signable_manifest` (walk +
hash + capability inference from the JS), `swap_pack_signing_summary`,
`serialize_swap_pack_manifest`, and `key_store` — so the CLI itself is thin assembly.
The Ed25519 signing key comes from a `--sign-key <file>` (created if absent) or, on
macOS, the login keychain under `pulp.reload.signing.<plugin_id>` / account `gen1`
(stored as a single-line base64 of the key blob); a freshly generated key prints a
loud provenance/backup banner and is NEVER silently regenerated (a corrupt keychain
entry is refused, not overwritten). The subcommand is GPU-gated only because the whole
CLI target is (`if(PULP_ENABLE_GPU)` around `add_subdirectory(tools/cli)`), so its
shell-out test `pulp-test-cli-swap-pack` runs in GPU builds.

### `pulp bake` — signed graph artifacts

`pulp graph` is the offline graph-file command. Keep its `validate --json`
result and error codes, `fmt` byte stability, `render` WAV output, read-only MCP
operation allowlist, `docs/reference/cli.md`, and
`docs/status/cli-commands.yaml` in sync. A new graph operation needs a shellout
test on the installed CLI path; the MCP wrapper must not expose file-writing
operations such as `fmt`.

The graph `probe` MCP operation resolves its matched sibling `pulp-cpp` from
the running MCP image, so an installed SDK consumer works outside a checkout
and cannot select a different CLI through PATH. It preserves CLI refusal
status in `isError` and uses bounded child execution. Keep the public consumer,
actual installed CLI/MCP parity test, and source-before-PDC/mixing semantics
together when changing the probe report.

The graph `report` operation prints the `pulp.graph.rt-report` JSON from
`pulp/host/graph_rt_report.hpp`. It prepares the graph with plugins unloaded,
so it never runs hosted plugin code, and it is read-only through MCP. Keep the
schema version, verdict names, and the shellout test in sync when changing it.

`pulp bake <input.pulpgraph> -o <output.pulpbake> --sign-key <file>` loads and
prepares the graph, lowers it to the bounded baked-plan format, and writes the
Ed25519-signed artifact atomically. `pulp bake verify <artifact> --trust <file>`
performs signature/trust and bounded-parse checks only; it never executes Custom
code or restores state. `--no-mint` is the non-interactive guard that refuses an
absent signing key instead of silently creating a new identity.

`pulp bake` never loads a plugin: `cmd_bake.cpp` passes
`GraphLoadOptions::load_plugins = false`, because the lowerability check
refuses hosted Plugin nodes anyway and loading one first would run whatever
library the graph file names, for nothing. There is deliberately no
`--allow-path` flag on bake (it could never produce a successful bake), and
`pulp host <path>` needs none either, since its positional path *is* the
operator's explicit choice. `pulp scan --in-process` is the only way CLAP
entry points run in the scanning process: by default `PluginScanner::scan`
runs each `.clap` in a `pulp-scan-worker` child, found beside the executable
(an installed SDK's `bin/`, or `tools/scan-worker/` in a build tree) or via
`PULP_SCAN_WORKER`, and when no worker exists CLAP is **skipped**, not scanned
in-process; `cmd_scan` reads `scan_report()` and prints the "pass
`--in-process`" guidance to stderr. Both behaviours are `pulp-cpp`-side; the
Rust front end forwards `bake` arguments untouched, while its own `scan` is
filesystem-only and never reaches the worker.

`tools/cli` is configured only when `PULP_ENABLE_GPU` is ON (root
`CMakeLists.txt`), so a GPU-off worktree has no `pulp-cli` target at all and
`cmake --build build --target pulp-cli` fails with "unknown target". To
compile-check a CLI edit there, run the compiler with `-fsyntax-only` using
the `FLAGS`/`DEFINES`/`INCLUDES` of a sibling target that links `pulp::host`
(for example `pulp-scan-worker`'s rule in `build/build.ninja`) plus
`-Itools/cli`; the real link still happens on the GPU-enabled `macos` gate.

Stateful Custom records persist the graph's authored/staged
`custom_state_blob`, not a live instance's `save_state()` result. This is a
load-bearing realtime boundary: bake may run while the graph processes, and the
Custom state callback has no concurrent-process contract. Disk load verifies
before parsing, rejects duplicate node/registry identities, requires exact
type/version/shape plus `create` + `load_state`, and fails with the exact node
when creation or state restore is rejected. Keep this behavior and its
rejection text aligned across `tools/cli/cmd_bake.cpp`,
`docs/reference/cli.md`, `docs/reference/signal-graph.md`, and the hosting
skill. No CLI flags changed in the stateful round-trip slice, so the command
manifest and slash-command inventory do not need a new entry.

`pulp audio compare` is the shipped CLI verb over the **dev-only Python Audio Quality Lab**
`compare` surface (`tools/audio/quality-lab/`, advisory measure→compare→judge). It is a thin
ORCHESTRATOR: `tools/cli/cmd_audio_compare.cpp` locates the opt-in managed tool
(`$HOME/.pulp/tools/python-envs/audio-quality-lab/run.sh`, via `tool_registry.hpp`
`locate_tool`) and forwards the `compare` verb + all flags to it — no numpy/soundfile/FFT ever
links into the MIT CLI. It parses arity locally (missing WAVs → exit 2), prints an actionable
`pulp tool install audio-quality-lab` hint + exit 1 when the tool is absent, and otherwise
passes the tool's stdout/stderr + exit code straight through (2 == could-not-measure/invalid,
never a judgment). When touching it, mirror: `cmd_audio_compare.cpp/.hpp`, the dispatch +
usage line in `cmd_audio.cpp`, `CMakeLists.txt`, `docs/status/cli-commands.yaml` (nested under
`audio`), `docs/reference/cli.md#audio`, the shell-out test `test/test_cli_audio_compare.cpp`
(help/arity/not-installed-hint/forward-and-passthrough via a fake `run.sh`), and the
`audio-harness` skill. The `/audio-compare` slash command wraps the SAME surface for agents, and the
`pulp_audio_compare` MCP tool mirrors this shipped verb (like `pulp_audio_render` mirrors
`pulp audio render`): handler `handle_audio_compare` in `tools/mcp/mcp_tools.cpp` (+ decl in
`mcp_tools.hpp`), tool JSON + dispatch + `using` in `pulp_mcp.cpp`, an `mcp_only` entry in
`tools/scripts/cli_mcp_parity_baseline.json`, and membership + required-arg coverage in
`test/test_mcp_server.cpp` + the `docs/guides/claude-code-plugin.md` tool table. A new `audio`
SUB-verb needs no CLI↔MCP parity *promotion* (the checker only tracks top-level `pulp`
commands), but a new MCP sub-tool still needs its baseline `mcp_only` entry. Distinct from the
gate-oriented `pulp audio validate compare` (null/spectral diff, nonzero exit): `pulp audio
compare` is an advisory *judgment*, never a gate.

**The shipped `pulp inspect` command exposes only static metadata and offline artifact audit.** Its public verbs are `profiles` and `audit`. Discovery, live capability queries, doctor, generic `--host`, `--port`, `--command`, `--params`, interactive REPL, typed mutation, and screenshot routes were retired with the legacy authority path. Do not recreate them as fallbacks; live operations belong to the canonical broker/control platform.

This is an intentional temporary capability reduction. Phases 4–7 retain the
replacement work for trusted launcher/host adapters, broker-routed typed
execution, supported-client migration, and shipping evidence.

**`pulp inspect audit ARTIFACT` is different from every live Inspector
subcommand.** It is a read-only Phase 1 artifact preflight and must never load,
execute, connect to, or activate the target. It reads the canonical
`dev.pulp.control/artifact-manifest@1` sidecar and verifies its profile,
build ID, frozen-registry digest, SHA-256 binary marker, declared capability markers, endpoint/eval boundaries,
and known external-surface markers. JSON is `pulp.control.audit.v1`; exit 0 is
pass, 1 is a fail-closed block, and 2 is invocation error. It remains compiled
when `PULP_ENABLE_INSPECTOR=OFF`; live commands still report unavailable. Keep
directory and direct-file identity checks equivalent: target and product names
must be safe sibling basenames, and an exact-named sidecar must still match the
artifact filename (with the supported `.exe` form) before consent is bound. Keep
canonical sidecar stems equal to their manifest target, never use a
marker-bearing sibling fallback for canonical evidence, and exclude
plugin-format subtrees from standalone scanning in every traversal. A macOS
`.app` keeps its sidecars in `Contents/Resources`, not beside the executable in
`Contents/MacOS` (Apple reserves it for code and a non `--deep` signature fails
on JSON there); resolve sidecar locations only through
`pulp::inspect::control_sidecar_directories()` and
`control_sidecar_executable_directory()`, which also keep the legacy location
readable, rather than joining paths onto the executable's directory. Keep
`cmd_inspect.cpp`, `cmd_inspect_unavailable.cpp`, `inspector_shipping_report.*`,
`docs/guides/development-inspector-shipping.md`, `docs/reference/cli.md`, and
`docs/status/cli-commands.yaml` aligned. It intentionally has no MCP tool until
the shared Product A client and canonical control-audit namespace land; do not wrap
the CLI as an MCP side door.

**Legacy inspector and Motion proxy tools are retired.** Do not expose a live
operation by shelling through `pulp inspect --command` or by adding a generic
`pulp_inspect_*` / `pulp_motion_*` wrapper. The remaining inspector MCP surface
is metadata-only; Trace tools and future live operations must use their
canonical control facade with explicit capability schemas and receipts.

Not every slash command wraps a `pulp` CLI subcommand. A slash command may
also document a developer-tool *surface* with no CLI backing — e.g.
`audio-inspect` opens the in-app Audio Inspector window
(`pulp::view::AudioInspectorWindow`, registered via `CommandRegistry`), so
it needs no `cli-commands.yaml` entry and no `pulp <name>` subcommand. When a
slash command is window/feature documentation rather than a CLI wrapper, skip
the CLI-source / manifest / `docs/reference/cli.md` steps and just keep the
`.md` and this cross-reference accurate.

### 4. Update docs
- [ ] Add/update section in `docs/reference/cli.md`
- [ ] If it changes capabilities: update `docs/reference/capabilities.md`
- [ ] If it's in the plugin: update `docs/guides/claude-code-plugin.md` command table

### 5. Update skills that reference CLI commands
- [ ] `grep -r "pulp <name>" .agents/skills/` — update any skill that calls this command

### 6. Update CLAUDE.md if needed
- [ ] If the command is referenced in the "CLI tool" code block
- [ ] If the command changes the build/test/validate workflow

### 7. Validate sync
```bash
python3 tools/scripts/cli_sync_check.py
python3 tools/scripts/check_cli_mcp_parity.py --mode=report
```

`cli_sync_check.py` unions the C++ command tables with Rust-native commands
from `experimental/pulp-rs/src/main.rs`. `check_cli_mcp_parity.py` uses the
same installed-command model by default, so a Rust-only command still needs
either a matching `pulp_<command>` MCP tool or an explicit
`tools/scripts/cli_mcp_parity_baseline.json` reason.

### `pulp forge catalog export` — selected-SDK semantic catalog

This repo-maintenance command joins `ForgeNodeDescriptor` vocabulary to the
constructed node's `CustomNodeBakedParam` ranges/defaults and emits
`pulp.forge-catalog.v1` JSON. Descriptors must remain number-free; adding a
range or default there creates a second authority and defeats the export.
The JSON keeps one numeric contract per applicable concrete realization,
explicit realization-axis settings, and realization-scoped named choices; do
not collapse differing factory defaults/ranges into one representative row.

`--json` is checkout-independent and prints the compiled projection. `--check`
and `--write` operate on `docs/status/forge-catalog.json`; the install rules
copy that checked snapshot to `share/pulp/forge-catalog.json`, which Forge reads
from its selected SDK prefix. Keep `cmd_forge.cpp`,
`forge_catalog_json.{hpp,cpp}`, `docs/status/cli-commands.yaml`,
`docs/reference/cli.md`, the Rust help inventory, the installed artifact, and
the hosting skill's descriptor contract aligned. The command intentionally has
no MCP tool: agents consume the committed/installed artifact, so keep its
`cli_only` parity reason current.

### `pulp authority` — routing-only authority navigator

`pulp authority list|query <id-or-alias> [--json]` routes an agent to the
existing native authority for a bounded capability family. It does not become
a universal catalog: registry rows carry locations, a descriptive native
query or validator, coverage/absence semantics, and `does_not_prove`, but no
copied semantic rows, support verdicts, operations, grants, or live receipts.
Never execute the stored route string.

Keep the command C++-owned. Add it to `help.rs::COMMANDS` so the installed Rust
banner advertises the unified surface, but do not add a Rust `Command` variant:
the unknown-subcommand path must delegate the original argv unchanged to the
sibling `pulp-cpp`. Pin that contract in `rollback_test.rs`. The source checkout
uses `docs/status/authority-navigation.json`; a downstream project resolves
the exact SDK selected by `pulp.toml` with materialization disabled, and an
SDK-installed CLI may use its exact adjacent `share/pulp/authority-navigation.json`.
A source-only row reports
`unavailable_in_installed_context`, and a standalone CLI-only release archive
without that SDK registry reports the registry unavailable. Do not search a
different checkout or SDK, or another installed SDK version.

The registry is installed into every SDK (`share/pulp/authority-navigation.json`),
so a row may describe a private authority but must not name the private
repository or a file inside it. The `dsp-survey-admission` row says "the DSP
survey admission protocol in the maintainers' private planning repository";
the Python and C++ validators pin that exact text, `test_cli_shellout.cpp` pins
the registry's SHA-256, and `cmake-share-files-no-host-identifiers` /
`cmake-pulp-install-layout` fail on a private repo, host name, home path or user
name anywhere under share/pulp (allowlist entries carry their reason).

This is intentionally CLI-only in the parity baseline. It describes the
separate offline MCP authority and the exact-instance live-control route; it
does not wrap either as a new generic MCP or control operation. The live row
must require a caller-supplied exact instance ID and must never point to
`pulp control instances`, because that management command can launch the
broker-owned ordinary Standalone host when inventory is empty.

### 8. Decide: does this need an MCP tool?

GPU recipe discovery is capability-independent. Keep every canonical recipe ID
visible in CLI help, the installed catalog, and the MCP schema even when the
selected build lacks an optional provider. Execution then returns a typed
`pulp.gpu-probe-result.v1` `unavailable` verdict with exit 2. Do not compile the
ID out of the registry or turn missing V8/Three.js support into an unknown
recipe or exception; agents need to distinguish an invalid ID from a valid
workflow that requires another SDK capability.

Every top-level CLI command is checked for MCP parity by
`tools/scripts/check_cli_mcp_parity.py`. The check enforces an
invariant: a new CLI command must either land alongside a
`pulp_<command>` tool in `tools/mcp/pulp_mcp.cpp` (with both a
`tools_list_json()` entry AND a `handle_request()` dispatch arm),
OR it must be added to `tools/scripts/cli_mcp_parity_baseline.json`
under `cli_only` with a one-line reason.

Decision heuristics for "does this deserve MCP exposure":

- One-shot RPC-shaped command (build, test, validate) → **YES**, add the MCP tool.
- Long-running watch/loop (dev, loop, run, host) → **NO**, baseline it.
- Trivial Bash equivalent (clean, version, config) → **NO**, baseline it.
- Interactive surface (design, ship) → **NO**, baseline it.
- **Repo-maintenance gate whose output is a COMMITTED artifact** (`coverage`,
  `dsp`) → **NO**, baseline it. These commands exist to fail CI when a
  generated file drifts from its source. An agent that wants the data reads the
  committed artifact — `docs/status/dsp-capabilities.json` — which is cheaper
  and more reproducible than a tool call, and the tool call could not be trusted
  for freshness anyway since it would report whatever the working tree happens
  to say. Give the baseline reason in that shape: what the artifact is, and why
  reading it beats invoking the command.
- Subcommand under an umbrella tool already present (audio, docs, inspect) → **NO**, baseline it (the umbrella's sub-tools cover the surface).
- Trust-boundary workflows with many reviewable subcommands (kit/content) →
  **YES for the umbrella and explicit MCP sub-tools.** Keep `pulp kit` and
  `pulp content` documented as top-level CLI commands, but expose agent-safe
  sub-tools such as `pulp_kit_plan`, `pulp_kit_apply`,
  `pulp_content_preview`, and `pulp_content_install` so MCP callers cannot blur
  inspect/preview/approve/apply boundaries. Add those sub-tools to the
  `mcp_only` baseline with a reason that they are sub-tools of the umbrella CLI
  command, not missing top-level CLI peers.
- `tools/cli/kit_commands.cpp` is a frozen refactor hotspot. Before moving kit
  command code, follow `tools/cli/KIT_COMMANDS_MODULE_MAP.md`: keep manifest
  validation, archive safety, publish policy, apply/remove mutation, profile
  verification, and dispatch in separate modules, and lower the hotspot ceiling
  when the split shrinks the monolith.

The gate runs in three places, all pinned to the same script:

1. `hooks/scripts/cli-plugin-sync.sh` — advisory `--mode=hint` after Edit/Write of
   `pulp_cli.cpp`, `pulp_mcp.cpp`, or the baseline JSON.
2. `.github/workflows/version-skill-check.yml` — enforcing `--mode=report`
   on every PR. Hard-fails if a new CLI command lacks both an MCP tool and
   a baseline entry.
3. The shipping pre-push gate stack (skill-sync / version-bump / compat-sync)
   — the parity check rides alongside.

Naming convention: hyphenated CLI command `import-design` ↔ underscored
MCP tool name `pulp_import_design`. The script handles the conversion
automatically; baselines should use the form natural to each side
(`cli_only` is hyphenated, `mcp_only` carries the full `pulp_` prefix).

When promoting an entry off the `cli_only` list, add the matching
`pulp_<command>` tool to `tools/mcp/pulp_mcp.cpp` and the parity check
will auto-detect the new coverage; remove the baseline entry in the same PR.

### Pairing a CLI verb with a timeline MCP tool

A read-only CLI verb that also wants an MCP peer in the timeline family hits
three things that are invisible from the CLI side.

**The generated timeline catalog is hard-capped at exactly ten operations.**
`tools/mcp/CMakeLists.txt` raises `FATAL_ERROR` unless
`timeline_mcp_tools.json` defines ten tools, checks each one's name against a
fixed ordered list, and `mcp_timeline_tools.cpp` carries a matching
`static_assert(bindings.size() == kTimelineMcpToolNames.size())`. Adding an
eleventh entry there fails the configure, not the build. An additional timeline
tool therefore ships as a hand-written descriptor fragment plus its own binding
array, concatenated into `tools_list_json()`; `control_mcp_tools_json_fragment()`
is the existing shape to copy. The cap is deliberate — the ten generated
operations are a frozen contract — so raise it only by changing that contract,
never to make room for a new tool.

**The published catalog mixes two renderings, so a substring needle asserts
provenance rather than presence.** Generated descriptors come out
pretty-printed (`"name" : "pulp_timeline_command_apply"`) while a hand-written
fragment stays compact (`"name":"pulp_timeline_view_outline"`), and
`tools_list_json()` concatenates both. A needle for one spelling silently
measures which side a tool was authored on. Parse the catalog and walk
`tools[].name` instead, and include a name that must be absent so the walk
itself can fail.

**The server binary and the MCP test target are separate targets.** Building
`pulp-test-mcp-timeline-tools` does not relink `pulp-mcp`, so an end-to-end
`tools/list` probe can read a stale server and report a correctly registered
tool as missing. Rebuild `pulp-mcp` before believing an absence, and pair the
probe with a tool that must be present — that control is what distinguishes a
stale binary from a real registration gap.

### Inspector MCP boundary

`pulp_control_profiles` is the canonical static profile reader;
`pulp_inspect_profiles` is its compatibility alias through Pulp 0.800.0 on
2026-10-01. The unrelated in-process `pulp_inspect_pending_requests` queue
reader remains. Canonical trace lifecycle uses `pulp_trace_start` /
`pulp_trace_stop`. Public `pulp trace start` / `stop` may pass an exact
broker-owned `--instance ID` through the private C++ compatibility bridge; it
must not enter the trace method params, and offline trace verbs must reject it.
Do not add discovery, live
capability/doctor, generic inspector RPC, mutation, evaluation, screenshot,
audio, DOM, parameter, or Motion wrapper tools. Authorized live operations must
use a canonical control capability with an explicit schema and receipt.

## Modifying a CLI Command

Same as above, focus on steps 2, 4, 5, 6, 7. Key risks:
- Changed args not reflected in `cli-commands.yaml`
- Changed behavior not reflected in slash command `.md`
- Skills calling the old invocation syntax
- Slash-command recipes must only name flags accepted by `pulp <cmd> --help`
  and `docs/status/cli-commands.yaml`. Do not invent convenience aliases such
  as `--formats`; for platform-gated defaults, document the real opt-in flag
  (for `pulp create`, `--targets android`) or omit the prompt entirely.
- An option's value list in `--help` must match what the parser accepts. Do
  not list a reserved or planned value: `pulp create --help` once offered
  `--ui rmlui`, which the parser refused. `test_cli_create_shellout.cpp`
  checks the `--ui` list in `create --help` against the accepted values.
- `/test` must invoke `pulp test` or `./build/pulp test`, not raw
  `ctest --test-dir build`; the CLI owns project-root resolution, cold-start
  builds, FetchContent cache preflight, and ctest passthrough. If slash-command
  arguments already contain ctest flags such as `--exclude-regex`, forward them
  after `pulp test` instead of wrapping the whole argument string in `-R`.
- Output path flags should accept both nested paths and bare filenames; guard
  empty `std::filesystem::path::parent_path()` before creating directories and
  add shellout coverage for the bare-filename case.

### `pulp content` archives are size-budgeted before extraction

`validate` / `install` / `update` admit a `.pulpcontent` archive from its central
directory before inflating anything: 4 GiB total, 1 GiB per entry and 65536
entries by default; `--max-pack-bytes <n>` lowers the byte caps and is a clamp,
never a raise (`clamp_content_install_bytes`). The budget (`pulp::state::ContentSizeBudget`
in `core/content/include/pulp/state/content_install_limits.hpp`) is shared with
the runtime installer, so a cap change belongs in that header, not in
`content_commands.cpp`. The CLI parses options per subcommand, so a new content
flag is added to each parser (and to `print_usage`), not in one place.

### `pulp build --seed-build` is best-effort by contract

`--seed-build[=<donor>]` (and `PULP_SEED_BUILD`) hands a fresh source
checkout's build dir to `tools/scripts/seed_build_dir.py` before the first
configure. The CLI side is deliberately thin: it decides applicability
(source checkout, no `--trace`, build dir absent and directly under the
root), passes the requested build type and `--examples` so the script only
accepts a matching donor, and treats exit 3 ("not applicable, nothing left
behind") and any failure the same way — print why, then configure from
scratch. Never let a seeding problem fail a build; the flag's whole value is
that it can be on by default in an agent's environment. The mechanics (APFS
`clonefile`, path retarget, `.ninja_deps` rewrite, `.ninja_log` rehash with
ninja 1.13's rapidhash, path-tainted binary drop) live in the script and its
`test_seed_build_dir.py` fixture, not in Rust; the Rust tests only pin the
argv contract and the fallback.

### `pulp build --trace` and the `trace` SDK profile

Perfetto is a build-time option, so making it reachable is a CLI problem, not a
tracing problem. Two seams carry it, and both refuse to hand back an artifact
they have not verified:

- `pulp build --trace` configures `-DPULP_TRACING=ON` into `build-trace/`,
  never into `build/`. The separate tree is deliberate: `PULP_TRACING` reaches
  every translation unit, so toggling it in one directory forces a full rebuild
  each way.
- `pulp sdk install --local --profile trace` is the forge-dev flow with tracing
  on, published under `sdk-dev/trace-v1/`. `tracing` is a field of
  `local_sdk::Identity`, so the content-addressed fingerprint differs and a
  traced and an untraced build of the same commit can never collide.

**The verification is the feature.** `validate_staged_install()` rejects a
traced staging directory unless `PULP_TRACING` is on in the cache, the runtime
archive contains the tracing ship sentinel (via `file_has_tracing_sentinel()`
from `ship_tracing_guard.hpp` — the same instrument `pulp ship` uses), and the
exported package declares `Pulp::tracing`. Publication is a rename after that
check, so a prefix under `trace-v1/` cannot promise tracing it lacks. The bug
this closes was a hand-copied `<version>-trace` prefix that contained zero
Perfetto and had inherited `kind=release` provenance from its source — the name
was the only claim anyone had checked.

Do not verify tracing by counting `nm` symbols. The sentinel is a retained byte
string placed for exactly this purpose, works on an installed archive, and is
already the instrument the ship guard trusts.

`PulpConfig.cmake.in` sets `PULP_HAS_TRACING` from `if(TARGET Pulp::tracing)`,
which the install rules export only under `PULP_TRACING=ON`. Consumers read the
capability instead of guessing from a directory name.

**`pulp build` is Rust-native — implement build flags in BOTH front ends.**
`Command::Build` routes to `cmd::orchestrate::build`, and only `--watch`,
`--install`, `--validate`, and `--format` delegate to `pulp-cpp`. A flag added
solely to `tools/cli/cmd_build.cpp` is invisible to the ordinary
`pulp build` path. `--trace` therefore exists in `orchestrate.rs` (flag
parsing, `check_trace_flags`, the build-dir choice) *and* in `cmd_build.cpp`
for the delegated branches. The same split bites status output: a `pulp status`
line added only to the Rust fallback never reaches installed users, because
installed status delegates to `pulp-cpp status`.

### A standalone `pulp build` configure needs the SDK prefix

The C++ `cmd_build` always passed `-DCMAKE_PREFIX_PATH=<resolved SDK>` for a
standalone project; the Rust `pulp build` did not, so `pulp create --no-build`
then `pulp build` (or any fresh build dir) let `find_package(Pulp)` take
whatever Pulp package was first on CMake's search path. With `~/.pulp/bin` on
`PATH`, that was the stale `~/.pulp/lib/cmake/Pulp` left by an old install,
which failed the version check. `experimental/pulp-rs/src/standalone_sdk.rs`
now finds an installed SDK in the same order as the C++
`resolve_standalone_sdk(materialize=false)` (`sdk_path`, the `sdk_checkout`
local build, `~/.pulp/sdk/<version>`, `latest` = newest installed), and when
none is on disk the build is delegated to `pulp-cpp`, which can download one.
Keep the two lookups in step. Only a fresh or migrated cache needs the prefix:
CMake keeps the cached value across reconfigures. The orchestrate unit-test
fixture `standalone_project` names an `sdk_path` so its configures stay
in-process; the shell-out cases are in `tests/orchestrate_parity_test.rs`.

### Configure defaults live in two parsers — change both

A fresh `pulp build` configure (and the `cmd_build` bootstrap that `pulp dev` /
`pulp loop` run) passes `-G Ninja` when ninja is on PATH,
`-DCMAKE_BUILD_TYPE=${PULP_BUILD_TYPE:-Release}`, and, in the source checkout,
`-DPULP_BUILD_EXAMPLES=OFF` unless `--examples`. The rules are one pure
function per language: `configure_default_args` in `orchestrate.rs` and
`pulp::cli::configure_default_args` in `tools/cli/configure_defaults.hpp`
(shared by `cmd_build`, `ensure_repo_build_configured`, dev, and loop). They
must agree, and each has its own tests (`orchestrate.rs` unit tests plus the
`build_configure_argv` shell-out in `tests/orchestrate_parity_test.rs`;
`pulp-test-cli-configure-defaults`). Two traps:

- **Never pass `-G` to an existing build dir.** CMake errors on a generator
  change. The functions only emit `-G` when there is no `CMakeCache.txt`, and
  only fill an *empty* cached build type — an explicit `PULP_BUILD_TYPE` is the
  one way to change a non-empty one.
- **A slow existing dir is migrated, not kept.** Build dirs an older CLI
  created stay Makefiles + Debug + examples ON forever otherwise (on m3,
  2026-09-27: 33 of 43 agent `build/` dirs). `stale_build_config_reasons` /
  `migrate_stale_build_dir` (both languages, same rules) move `CMakeCache.txt`
  and `CMakeFiles` into `build/.pulp-pre-migration/` and print one
  `Reconfiguring … (was: Unix Makefiles, Debug, examples ON)` line when the
  cache has a Makefiles generator and ninja is available, an empty or `Debug`
  build type `PULP_BUILD_TYPE` did not ask for, or examples ON without
  `--examples`. Xcode / Visual Studio caches are left alone. Rust calls it in
  `build_with_dependency_policy`; C++ in `cmd_build`, and dev/loop call it
  before their "is it configured?" check so their `cmd_build` bootstrap runs.
  `PULP_KEEP_BUILD_CONFIG=1` is the opt-out. A cache without
  `CMAKE_GENERATOR` is a test fixture, not a real configure, and never
  migrates — keep fixtures that way unless the test is about migration.
- **A command that needs an example target must ask for it.** Examples are off
  in a fresh dev tree, so anything that builds `pulp-design-tool` (or another
  `examples/` target) passes `examples=true` / `--examples`; `pulp design` and
  `pulp dev --design` do. Forgetting it reads as "unknown target", not as a
  configure problem.

### The shared WebGPU runtime is CLI payload, not only broker payload

`pulp-cpp`, `pulp-mcp` and `pulp-import-design` link
`@rpath/libwgpu_native.dylib` with `LC_RPATH @loader_path` (Linux: `$ORIGIN`,
`libwgpu_native.so`), so the runtime must sit in the install directory beside
them. The release archive ships it flat there, and a flat unpack always
works, which is why the release smoke never saw the break. `install.sh` used to
exclude it from the ordinary extraction and hand it only to the control-broker
transaction, which copies it after activation succeeds and rolls it back when
activation fails or is refused. Any broker failure (a stale LaunchAgent plist,
a custom root) left v0.876.1's `pulp-cpp` dying in dyld, and every command that
delegates to it (`pulp doctor`, `pulp loop`, `build --watch/--validate`) died
with it. `pulp upgrade` never installed the runtime at all.

Now both paths install it as ordinary payload first (`install.sh`'s tar
extraction; `install_extracted()` via `shared_runtime_basename()`), and the
broker transaction backs up and restores that copy. Guard:
`tools/scripts/check_installed_rpaths.py <install-dir>` resolves every Mach-O
dependency against the INSTALLED tree; the `install-rpath-closure` ctest runs
`install.sh` on real compiled fixtures with a failing broker and requires a
clean result. The release smoke (`release-cli.yml`, Unix legs) installs the
artifact it is about to publish through the default branch's `install.sh`
(`PULP_INSTALL_ARCHIVE`, no download) and runs the checker on the installed
tree, since the flat unpack it did before could not see this class. Any edit
to `tools/install/install.sh` or `install.ps1` must regenerate
`tools/install/SHA256SUMS` (`install-sha256sums-current` ctest): the README's
verify-before-install recipe checks the website copy, which is main's, against
it, and a stale entry fails that recipe for every user, and it also checks that a stale runtime already in the install
directory is replaced. The broker is optional, so `install.sh` reports a
failed activation as a warning and exits 0. Never "fix" a missing runtime
with a symlink to `~/.pulp/lib`: that directory is an old SDK install prefix holding an unrelated wgpu build,
and the broker transaction refuses a symlink at the runtime path.

The shell installer runs version probes on the destination volume so a
non-executable temporary directory can still hold the download.

Test Windows installer recovery with `test/test_installer_checksums.ps1`
under Windows PowerShell 5.1 and PowerShell 7. Keep the staged file ID and
SHA256 checks together. A failed flush on retry must preserve the backups.
Exercise the printed command with a complete second installation on PATH,
an alias, a function and a script. Only launch known fixtures in a controlled
test. Keep the process MCP override independent of the user setting.

### A stale installed CLI applies ITS defaults — the stale-CLI guard

Because the configure defaults above live in the binary, a `pulp` on PATH that
is hundreds of releases behind the checkout silently configures it the way its
own release did: Makefiles, no build type, examples ON, and a `cmake --build`
with no `-j` (serial under Makefiles). It prints no error. Measured on m3
(2026-09-27): installed `~/.pulp/bin/pulp` v0.305.0 against a v0.876.1 checkout,
40 of 46 agent-worktree caches were `Unix Makefiles`, and about 70% of the
agent `pulp build`-family launches that week resolved to the installed binary
rather than `./build/pulp`.

There is no tolerance for drift, in three layers:

- **In the Rust CLI** (`experimental/pulp-rs/src/stale_cli.rs`, called first in
  `main()`, before the `PULP_USE_CPP` rollback lever). In a Pulp source
  checkout, any version difference between the running CLI and the checkout
  re-runs the command through `build/pulp` (`PULP_STALE_CLI_REDIRECTED=1`
  stops a second hop; the checkout's own binary always runs). When there is no
  `build/pulp` yet, `build`/`dev`/`loop`/`run`/`test` build it first:
  `setup.sh --deps-only` plus a Release, examples-OFF configure for a fresh
  tree, then `tools/ci/governed-build.sh cmake --build build --target
  pulp-rust-cli pulp-cli`; only a failed build refuses. Other commands run with
  a note rather than a cold build. In an SDK project the five build-family
  commands refuse when `sdk_version` or `cli_min_version` is newer than the CLI.
  Bypass: `--allow-unsupported-sdk` (the Rust build parser swallows it so it
  never reaches `cmake --build`) or `PULP_ALLOW_STALE_CLI=1`.
- **Auto-update** (`hooks/scripts/pulp-cli-autoupdate.sh`, run by
  `check-pulp-cli.sh --session-start`): at most every 6 h it resolves the
  latest tag from the `github.com/.../releases/latest` redirect (not the REST
  API, which 403s under rate limits), and when `~/.pulp/bin/pulp` is behind,
  runs THAT tag's `install.sh` pinned with `PULP_VERSION`, CLI only, in a
  detached background job, logging one line to
  `~/.pulp/state/cli-autoupdate.log` that the next session reports. It refuses
  an installer that still excludes `libwgpu_native.dylib` (it would strand
  `pulp-cpp`). Opt out with `PULP_AUTO_UPDATE_CLI=0`; CI never runs it.
- **The session banner** (same hook): prints `STALE CLI` for a CLI any amount behind
  the checkout, which is what a host with a CLI older than the guard sees.

Traps:

- **Pulp's project name is `Pulp`, capitalised.** Both layers match
  `project(Pulp …)` case-insensitively and require it; a tree that merely has
  `core/` and a `CMakeLists.txt` (the shell-out fixtures use
  `project(VersionFixture VERSION 1.0.0)`) is not a Pulp checkout and must not
  be gated by its unrelated version.
- **Only a release identity gates.** The CLI version counts only when CMake
  baked `PULP_RS_BUILD_VERSION` (or a test sets `PULP_RS_CLI_VERSION`). A plain
  `cargo build` reports the crate's `0.0.1`, which would refuse every build in
  the checkout.
- **Covered by** `pulp-rust-stale-cli-guard` (cargo `stale_cli` filter: unit
  cases plus `tests/stale_cli_test.rs` driving the real binary through stub
  `cmake`, `setup.sh` and `governed-build.sh`, including build-then-rerun),
  `pulp-cli-autoupdate-hook`, and `check-pulp-cli-hook`.

### `pulp status` — build-governance tier line

`pulp status` reports the active host-resource governance tier via a
`Build governance: Tier N (…)` line, backed by `detect_build_governance()` in
`tools/cli/tartci_lease.cpp`. Detection is fail-safe (never throws): Tier 2 when
`TARTCI_ORCHARD_URL` is set, else Tier 1 when a resolvable `tartci`
(`PULP_TARTCI_BIN` or PATH, unless `PULP_TARTCI_LEASES=0`) answers
`tartci host-profile` (surfacing its `PULP_BUILD_JOBS` / `PULP_BUILD_MEM_BUDGET_MB`),
else Tier 0 (the CLI's built-in bounded builds). Coverage lives in
`test/test_cli_tartci_lease.cpp`. Keep the tier semantics in step with the
lease-acquisition path in the same file.

`pulp status` and the default `pulp doctor` also share the optional `Control
broker` check from `run_doctor_checks()`. It calls `probe_control_broker()` with
the deterministic local endpoint and no `ControlPeerExpectation`, so the probe
is connection-only: it must not prepare the runtime directory, remove a stale
endpoint, start a child/daemon, open a session, consume admission, register, or
grant. An accepting socket is therefore `reachable-unverified`, never healthy
or verified; absence is nonfatal. Keep the check in the doctor registry so
`doctor list` discovers it and `doctor --only "Control broker"` short-circuits
every unrelated probe. Status must invoke it before the SDK-mode early return.

The installed Rust `pulp status` delegates to the sibling `pulp-cpp status`
when available so there is one socket/protocol implementation. The Rust-native
renderer remains a fallback for Rust-only builds; do not copy the carrier or
control codec into Rust merely to avoid the delegate. When adding status output
that exists in the Rust fallback first, mirror it in `cmd_misc.cpp` before
making installed status delegate, so the delegation does not drop existing
diagnostics.

### Package command CMake generation

`pulp add` can now generate CMake for source-backed FetchContent packages, not
only header-only packages or upstream-exported targets. The registry's
`cmake.sources` field means "compile these fetched source files into the
declared target." Keep that behavior centralized in
`package_commands_util.cpp` so guarded and unguarded blocks stay identical
except for their surrounding `if(...)` condition.

When adding a new generated-target package shape, update all four surfaces in
one PR: `tools/packages/registry-schema.json`, `package_registry.{hpp,cpp}`,
the CMake block generation helpers, and `test/test_cli_package_commands.cpp`.
`mts-esp` is the reference source-backed case: generated static target,
position-independent code, include dir rooted at the fetched source, and
`${CMAKE_DL_LIBS}` linked when available.

Some header-only packages should be fetched source-only because their upstream
`CMakeLists.txt` builds tools/tests or exports a target shape Pulp does not want
to impose on plugin projects. Set `cmake.add_subdirectory=false`; generation
must use `FetchContent_MakeAvailable()` with an inert `SOURCE_SUBDIR`, then
create the declared interface target itself. `sst-tuning-library` is the
reference case.

Every generated block now uses the inert `SOURCE_SUBDIR pulp-package-populate-only`
and hands `add_subdirectory` to `_pulp_package_make_available(<id> <commit>
<integrity> ON|OFF)`, because the package must be populated and its archive
digest verified BEFORE its own CMake runs. Blocks are rendered from the lock
entry (full commit + integrity), never from the registry tag.

### Package pinning: two implementations, one recipe

`pulp add` / `pulp update` live twice: Rust (`experimental/pulp-rs/src/cmd/pkg.rs`
+ `src/pkg/pin.rs`, what the user-facing `pulp` dispatches) and C++
(`package_commands_*.cpp` + `package_pin.hpp`, reached as `pulp-cpp`). Change
both or neither. Gotchas:

- `git ls-remote <url> <tag>` with a ref pattern drops the peeled `^{}` line, so
  an annotated tag resolves to the TAG OBJECT id, not the commit. List all tags
  (`ls-remote --tags <url>`) and filter in code. The `rev-parse <id>^{commit}`
  equality check after the fetch is what catches this; keep it.
- The integrity hashes `git ls-tree -r -z --full-tree <commit>`, never `git
  archive` (attributes, CRLF config and `export-subst` change archive bytes). The
  CMake side writes the listing with `OUTPUT_FILE` because CMake strings cannot
  hold the NUL separators. Never cache a passing verification: the checkout can
  be edited between configures.
- The CMake verifier text exists once, in `tools/packages/pulp-packages-verify.cmake`.
  Rust `include_str!`s it; the C++ raw string is asserted byte-for-byte equal to
  it by `test_cli_package_commands.cpp`. Edit the file, then paste into C++.
- Tests pin through an injected pinner (`run_add_with` / `set_source_pinner_for_testing`);
  real-git coverage uses a `file://` fixture repo, so no test touches the network.

### `pulp dev --hot-dsp` — live DSP hot-swap dev loop

`pulp dev --hot-dsp` (cmd_dev.cpp) is a watch-loop MODE flag, not a new command.
It sets `WatchOptions::hot_dsp`, which `watch_loop()` (cli_common.cpp) reads to
**suppress the post-rebuild relaunch**: the launched app stays alive and its
`ReloadableShell` filesystem watcher hot-swaps the rebuilt DSP logic library in
place (relaunching would kill the plugin + lose audio/UI state). Gotchas:
- `--hot-dsp` requires `--run <target>`; cmd_dev errors (exit 2) otherwise.
- Only meaningful for a **reloadable-shell** target (one whose processor is a
  `ReloadableShell`); for a plain plugin it just means "don't relaunch." The CLI
  deliberately doesn't inspect the target — it only changes relaunch behavior.
- The rebuild must produce the logic library the shell watches; a normal
  `cmake --build` of the project rebuilds it, and the shell's poll picks it up.
- `pulp loop --ar-swap-from` is **retired** to a redirect that points here — it
  no longer prints a bare not-implemented notice (cmd_loop.cpp). If you touch the
  reload dev loop, keep that redirect message accurate.
- The C++ delegate (`pulp-cli`) is GPU-gated (`PULP_ENABLE_GPU`), so a GPU-off
  worktree can't build/run it; verify CLI edits via a `-fsyntax-only` parse and
  rely on the GPU-on CI lane for the link + shell-out `--help` assertion.
- Parser-order fixes that preserve the documented command surface still need
  tests proving malformed argv is rejected before platform guards or side
  effects, especially for commands like `pulp ship release` where macOS-only
  execution follows cross-platform flag parsing.
- Shell-out wrappers that build a command string must quote resolved repo/config
  paths and every forwarded user argument before interpolation. For passthrough
  commands such as `pulp docs build-site`, add a fake-tool PATH test that records
  argv from a nested cwd and includes spaces in forwarded paths, so config
  discovery and argument preservation do not depend on the real external tool
  being installed.
- Platform-specific flags are still parsed cross-platform but only *act*
  inside a platform `#if`. E.g. `pulp ship package --format appimage --binary
  <exe> [--icon <png>]` parses everywhere, yet only the `#if defined(__linux__)`
  arm routes to `pulp::ship::create_appimage`; on other platforms the flags are
  accepted-but-inert. Document the flag in `cli-commands.yaml` regardless, and
  put the behavioral assertion in a platform-gated unit test (here:
  `test_linux_packaging.cpp`) rather than a cross-platform shellout, since the
  required macOS lane can't exercise the Linux-only branch.
- `pulp ship package` (macOS) DEFAULTS to a single component-selectable `.pkg`:
  it collects every built format into one `create_combined_pkg` call so the
  installer shows a **Customize** pane (one pre-checked, toggleable choice per
  format) — users are never forced to install every format. `--separate` is the
  legacy per-format-`.pkg` path; `--dmg` makes disk images. Discovery scans the
  whole `build/{VST3,CLAP,AU,Standalone}` tree, so a multi-example build bundles
  EVERY plugin's formats (dozens of choices) unless you pass `--product <name>`
  to scope to one product's bundles (also names the installer). Verify a real
  installer by unpacking its `Distribution` (`xar -xf … Distribution`) and
  checking for `<options customize="allow">` + one `<line choice>` per format —
  a flat `Bom/Payload/PackageInfo` archive is a bare `pkgbuild` with NO Customize.
- `pulp ship package` (macOS) exits 1 when any installer fails or nothing was
  packaged. It used to print `FAILED to create combined installer` / `Created
  0 .pkg` and exit 0, so `release` went on to notarize nothing and a script saw
  success. Every `FAILED` branch bumps `failed_count`; a new packaging branch
  must do the same.
- `pulp ship` resolves its root with `resolve_active_project_root()`, so it runs
  in an SDK consumer project (`pulp.toml`, no `core/`) as well as the checkout.
  Anything it takes from Pulp itself goes through `ship_support_file()`: the
  checkout path first, then the selected SDK's `share/pulp/ship/` (installed by
  `PulpInstallRules.cmake`, asserted by `test_pulp_install_layout.cmake`). A
  new checkout-relative path in `cmd_ship.cpp` (scripts, templates) needs the
  same treatment, or `ship` breaks for every consumer project again.
- A subcommand that must work BEFORE a build exists (e.g. `pulp ship doctor`,
  which makes signing non-interactive) has to be dispatched *above*
  `cmd_ship`'s `build/CMakeCache.txt` guard — that early-return fires first and
  would otherwise reject it with "Build directory not found." Put such handlers
  right after the root resolution.
- `pulp ship doctor` shells out to `tools/scripts/ensure_signing_ready.sh` (the
  canonical logic + its own `test_ensure_signing_ready.sh`); the C++ side is a
  thin pass-through, and macOS `ship sign` invokes it as a **mandatory quiet
  preflight**. A doctor failure must return before any production `codesign`;
  never append `|| true`, warn-and-continue, or accept a login-keychain
  identity as ready. The doctor requires full partition authorization and a
  real timestamped probe against the dedicated keychain. Android signing stays
  outside this macOS preflight. Keep secrets in `~/.config/pulp/secrets/`, never
  the repo.

### The Rust CLI's cargo tests run in ctest — all of them

Until 2026-09-27 only two filtered slices (`trace_gpu_analysis`, `stale_cli`)
ran anywhere in CI: 75 of the crate's 1,200 tests. Five had gone red on main
unnoticed, and three of those were real defects: `pulp upgrade`'s
import-design runtime completeness list was 13 of the 18 shipped files,
`pulp trace open` answered a request that arrived a moment after the
connection with a 404 (an accepted socket inherits the listener's
`O_NONBLOCK` on macOS, where a read timeout does nothing), and the help banner
fixture missed `gpu`. Running them from ctest found a sixth: the
`pulp upgrade --install` cargo-artifact guard only recognized `target/`, not
the CMake build's `cargo-target/`, so the guard test fell through to a live
GitHub API call. `pulp-rust-cli-cargo-tests` now runs every unit and
integration target (`--lib --bins` plus each globbed `tests/*.rs`), and
`pulp-rust-cli-doc-tests` the doctests. The one exclusion is
`trace_gpu_analysis_tool_test`, which fails closed without the SDK-matched
`trace_processor` and is run by `pulp-rust-gpu-trace-analysis-integration`.
A new `tests/*.rs` file is picked up at the next configure; a new exclusion
needs a named reason in `experimental/pulp-rs/CMakeLists.txt`.

### Cargo tests share one process: one env lock, no process-wide side effects

`cargo test` runs a crate's unit tests as threads of one process, so the
environment, the cwd and PATH are shared. Once the whole suite ran in the
gate (`pulp-rust-cli-cargo-tests`) this ejected a merge group on a loaded
host. Rules that keep it deterministic:

- **One lock.** Mutate env only through `test_support::EnvVarGuard` (or
  while holding `test_support::ENV_LOCK`). A second, module-local mutex
  guarding the same variables serializes nothing: `trace_fetch`'s
  `ENV_MUTEX` set `PULP_HOME` while `tool` tests read it, and is now an alias
  of `ENV_LOCK`.
- **Pin what the code reads, not just what you set.** A test that relies on
  "pulp-cpp is not on PATH" must pin `PULP_RS_NO_FALLTHROUGH=1`; on a host
  with an installed `pulp-cpp` the doctor tests ran it for real.
- **No process-wide state from production paths.** `delegate_with` used to
  `set_var(PULP_RS_FALLTHROUGH)` on the running process, which made every
  later delegation in it report Disabled; tests passed or failed by run
  order. The marker now goes to the child only.
- **Stubs must not answer for other tests.** A PATH stub inherited by a
  concurrent test's subprocess gets that test's calls too; the recorder
  `shipyard` stub records only `metrics` calls and renames its file into
  place, and the reader waits for a complete record.
- **Own target dir, one at a time.** Every cargo ctest uses
  `build/experimental/pulp-rs/cargo-test/target` (still a `target` path, so
  the upgrade guard treats it as a cargo artifact) under
  `RESOURCE_LOCK pulp-rs-cargo-test`, instead of several `cargo test`s
  blocking on the product build's cargo dir.

Proof bar used: the suite 20 times under 8 busy cores, 0/20 failed;
the same with `EnvVarGuard`'s lock removed, 20/20 failed.

### Rust CLI cutover path convention

Rust CLI commands that spawn an external analyzer over caller-supplied
artifacts must bound the complete resource boundary: reject oversized input
before launch, cap combined stdout/stderr, enforce one monotonic deadline, and
terminate the complete descendant tree (Unix process group or Windows Job
Object) without an unbounded reap or pipe-reader join. The named GPU analyzer
in `trace_gpu_analysis.rs` is the reference implementation: 512 MiB input,
4 MiB combined output, and 120 seconds. Preserve its oversize, hanging-child,
flooding-child, and planted-negative controls when changing subprocess code.

`pulp control` is the canonical capability-control namespace. It is a C++
delegate listed in Rust help and reached through the single installed sibling
fallthrough. It accepts exact `--instance` IDs and typed registry operations;
never add host, port, discovery-file, newest-instance, human-label, or raw
protocol flags. Grant requests remain broker-consent-owned, and artifact reads
remain connection-bound through `ControlClient`. The installed broker may
rebind its client ID and bounded grants across separate CLI processes only after
every new connection independently passes kernel and static-code authentication;
never persist a bearer token or accept a client-supplied durable principal.
The `/control` slash command is its discovery and safe-operation workflow. Keep
it exact-instance and typed: it may guide profiles, instances, status, grants,
call/watch, revoke, trace, and audit, but must not add a generic raw method,
host/port selector, newest-instance heuristic, or design-time capability claim.
`cmd_control.cpp` must also remain compilable when `PULP_ENABLE_INSPECTOR=OFF`,
where the `pulp::inspect-client` target is intentionally absent. Guard broker /
client headers, helpers, and live execution with the target-derived availability
macro; keep offline `control profiles`, `control capabilities`, and `control
audit` operational, and have live commands fail explicitly with
`control-unavailable`. Pin both sides with an inspector-off shell-out test and a
forge-dev SDK build/probe.

The operations a Vellum-UI Standalone does not serve are listed three times: `kVellumControlGaps`
(`tools/cli/control_vellum_guidance.hpp`), `vellum_mode_control_guidance()` in `pulp_mcp.cpp`, and the
`contract` branch of `PulpPlugin.cmake`. When one starts being served, remove it from all three and from
the table in `docs/reference/capability-control.md`. Add guidance only to a typed `not_built` or
`capability-unavailable`: a consent or connection failure is not evidence that the target lacks it.
Both front ends compare the operation with the instance record's `capabilities`
(`tools/cli/control_target_capabilities.hpp`) before they request a grant. Keep that order: the broker
grants the part of a profile the target has and then answers `permission-denied`, which hides the gap.

`control capabilities` is the offline catalog verb: it answers "what can be
called and what gates it" with no broker connection and no live instance, the
same admission shape as `profiles`. Its `--json` prints
`serialize_control_registry()` verbatim rather than projecting the registry a
second time, so the CLI cannot drift from the manifest digest; reach for a
hand-rolled projection only if the canonical one stops carrying a term the CLI
needs, and then fix the canonical one. That function lives in the
`pulp::inspect-protocol` target the CLI links unconditionally, which is why the
verb survives an inspector-off build. Listing an operation is never a grant —
keep that sentence in the human output, because an offline catalog reads like
an authority list otherwise.

When a typed operation is added to `control_manifest.cpp`, the operation matrix
in `docs/reference/development-inspector-capabilities.md` must gain its row.
`inspector_truth_check.py --write` regenerates it; the same script's `--check`
mode fails the build without it. A capability row alone no longer satisfies the
gate, because a second operation on an already-documented capability used to
ship undescribed.

Negative-control a CLI shell-out test with `confirm_failure.sh --subject
build/tools/cli/pulp-cpp --target pulp-cli` and `--test` naming the test binary
itself (see "`confirm_failure.sh` needs `--subject` for a shell-out CLI test"
above). The subject is what it fingerprints and rebuilds; the test binary only
drives it.

For `control call` and `control watch`, `--timeout-ms`, and for their typed MCP
operation counterparts, `timeout_ms`, are each one absolute operation deadline,
not a fresh budget per transport step. Connect, enroll, exact-instance inventory,
implicit grant issuance, negotiation, and request dispatch must each receive only
the remaining duration; derive the broker request deadline from that same
monotonic budget.

Phase 11's copyable CLI and MCP recipes have one source:
`examples/capability-control/control-examples.json`. Regenerate
`generated/cli-walkthrough.sh` and `generated/mcp-tools.jsonl` with the sibling
`generate_examples.py`, then run it with `--check`. The generated walkthrough
must use `pulp` on PATH only—never `./build`, a source-tree script, host/port,
or a raw Inspector selector—because it is installed under
`share/pulp/capability-control/` for clean-machine use.

Operation mapping is mechanical: `dev.pulp.state/read@1` becomes
`pulp_control_state_read`; CLI uses `pulp control call --instance ID
dev.pulp.state/read@1 --params JSON`. Management pairs are
`instances`/`pulp_control_instances`, `status`/`pulp_control_status`,
`grant-request`/`pulp_control_grant_request`, and
`revoke`/`pulp_control_revoke`, and `profiles`/`pulp_control_profiles`. Do not
teach a generic MCP call tool. T0 offline
render examples require an exact job instance, broker-issued render grant, and
opaque launcher-trusted input artifact ID; no read/develop profile implicitly
grants render. Critical evaluation likewise requires an explicit broker-issued
grant backed by single-use broker-owned consent—MCP annotations or UI approval
are never authority. `pulp control grant-request` therefore requires exactly one
of `--profile PROFILE` or `--operation OPERATION`; use
`--operation dev.pulp.runtime/evaluate@1` for RuntimeEval because it is
intentionally absent from reusable profiles. The CLI accepts only grantable
typed registry operations and forwards `operation_id`; it never accepts a raw
method or generic capability token. Likewise, `control call` and `control watch`
without `--grant` request the exact operation rather than silently falling back
to a reusable read profile; an explicit `--profile` remains an intentional
broader selector.

After the v0.78.1 cutover, the user-facing CLI is Rust `pulp`. Release
archives install `pulp` plus sibling `pulp-cpp`, and source builds stage the
Rust binary at `./build/pulp`. Slash-command examples should prefer `pulp`
on PATH for installed users and `./build/pulp` for source-tree examples.
Do not point new docs at `./build/tools/cli/pulp`; that path was the old
C++ default. Use `pulp-cpp` only when documenting fallthrough, rollback, or
debug comparisons.

Config keys consumed by a C++ leaf command still require user-surface parity
across `experimental/pulp-rs/src/config.rs`,
`experimental/pulp-rs/src/cmd/config.rs`, and `tools/cli/cmd_config.cpp`.
For example, browser-backed design import owns
`import_design.browser=auto|managed|system`; its one-session override is
`PULP_DESIGN_BROWSER_MODE`, while an explicit executable path remains a
separate higher-precedence override. Update both help implementations and add
validation tests when introducing a cross-language key.

### `pulp import` — framework-importer substrate

`pulp import` (`tools/cli/cmd_import.cpp` + `import_run.{hpp,cpp}` +
`import_detect.{hpp,cpp}` + `import_spi.{hpp,cpp}` + `import_emit.{hpp,cpp}` +
`import_emit_scan.{hpp,cpp}`) reads an existing audio-plugin project read-only
and emits a Pulp migration scaffold. The SDK owns only the *generalized*
substrate; the framework-specific parsers are **vendor-specific add-on tools**
in their own private repos, driven over a JSON-over-stdio SPI.

Gotchas / invariants when touching this surface:

- **`cmd_import.cpp` is arg-parse + dispatch only.** The SPI-verb orchestration
  (`run_detect` / `run_inspect` / `run_emit` and their shared helpers —
  framework-index + importer resolution, the SPI request/response envelope
  `run_verb`, the analyze/emit payload builders, the independent output gate,
  and scaffold materialisation) lives in `import_run.{hpp,cpp}` under namespace
  `pulp::cli::import_run`. `cmd_import.cpp` only parses flags into
  `import_run::ImportOptions` and calls the three `run_*` entry points. Keep new
  verb logic in `import_run.cpp`; keep `cmd_import.cpp` small. Both files (and
  any new `tools/cli/*import*` file) must stay vendor-free — the
  `pulp-test-cli-import` directory scan asserts no `juce`/`iplug`/`steinberg`/
  `wdl` token appears in any of them.

- **Vendor-agnostic is enforced.** SDK code, mainline tests, and generic CI
  name NO vendor or framework. The ONLY place real markers (`.jucer`,
  `juce_add_plugin`, iPlug `PLUG_NAME`, `Steinberg::Vst::`, …) may appear is
  the DATA file `tools/import/known-frameworks.json`. Tests use a NEUTRAL id
  (`example-framework`) and a temp index. `test_cli_import.cpp` has a guard
  that greps `tools/cli/*import*` for `juce/iplug/steinberg/wdl` — keep new
  import code clean of those tokens (put markers in the data file).
- **Detection markers are DATA, not code.** `import_detect.cpp` only knows
  the *shape* of a marker (`file_glob` / `content_match` + `weight`), never a
  specific marker. Add a framework by editing the JSON index, not the engine.
- **The Rust front routes `import` via fallthrough automatically.** `import`
  is NOT a declared clap subcommand in `experimental/pulp-rs/src/main.rs`, so
  it hits `ErrorKind::InvalidSubcommand` and `clap_exit_code` delegates to
  `pulp-cpp`. You still add an `Entry` to `help.rs::COMMANDS` so the usage
  banner lists it (and the C++ `commands[]` table in `pulp_cli.cpp`).
- **SPI version is negotiated every call.** `import_spi::check_version`
  compares the importer's response `spi_version` against the registry's
  `[spi_min, spi_max]` window and fails loudly ("upgrade Pulp" vs "upgrade
  the importer"). Never silently proceed on a mismatch.
- **The SPI request goes in on real stdin.** `import_spi::run` writes the
  one-line request to a temp file and redirects it into the importer through
  the shell (`/bin/sh -c '<cmd> < tmp'` / `cmd /c`), because
  `ChildProcess::run` captures stdout but doesn't feed stdin. Reads the first
  non-empty stdout line as the response envelope.
- **Importer fields on `ToolDescriptor` are optional.** `frameworks`,
  `spi_min`/`spi_max`, `sdk_min`/`sdk_max`, `capabilities`, `health_check`
  are parsed only when present. Don't add a fake vendor entry to
  `tool-registry.json`; the loader tolerates their absence.
- **`emit` materialises a real scaffold; the SDK writes + gates the output.**
  `detect`/`inspect`/`emit` are all real. `emit` runs `analyze` → ProjectIR
  then the SPI `emit` verb → an **EmissionManifest** (the importer PROPOSES
  files, never writes them). The SDK then: parses the manifest
  (`import_emit::parse_manifest`), runs the independent **output denylist scan**
  (`import_emit_scan::scan_manifest`) over every `generated`/`stub` file,
  computes a write-plan that rejects any path escaping `--output`
  (`compute_write_plan`), writes each file (inline `content`, or a verbatim
  `copy_from` copy for `copied-user-file` provenance), and writes
  `migration_status.json` + `.pulp-import-provenance.json`. Parse / write-plan /
  scan are **pure functions over structs** so they unit-test without spawning;
  the spawn/IO is a thin shell in `cmd_import.cpp`.
- **The output scan is data-driven, not hardcoded.** Keep the independent
  denylist vendor-free: `denylist_from_known_frameworks()` builds it from the
  known-frameworks index's `content_match` markers (the ONE place real tells
  live). Do NOT hardcode `juce`/`iplug`/… tokens in `import_emit_scan.cpp` — the
  vendor guard greps for them. `copied-user-file` provenance is EXEMPT from the
  scan (it's the user's own DSP); only `generated`/`stub` content is scanned.
  Watch comment wording too: a literal `.jucer` in a comment trips the `juce`
  substring guard.
- **The importer may double-wrap the IR.** When `emit` hands the analyze result
  back as `project_ir`, an importer that frames analyze as `{"project_ir": IR}`
  must unwrap its own envelope (the SDK passes the analyze `result` verbatim).
  If a scaffold comes out with empty formats / pass-through-only DSP, suspect a
  double-wrapped IR on the importer side, not the SDK.
- **`inspect`/`emit` are gated by the IMPORTER_TERMS accept-to-run gate**
  (`import_terms.{hpp,cpp}`, `run_gate`). The terms BODY is vendor DATA carried
  on the add-on's `ToolDescriptor` (`terms_text`/`terms_version`/`vendor_id`) —
  the SDK ships no terms body and names no vendor, it only surfaces + hashes the
  text and records acceptance under `~/.pulp/importer-terms-accepted.json`
  (honours `$PULP_HOME`), keyed by importer id + an FNV hash of the terms.
  A changed body → new hash → re-prompt. `--accept-importer-terms` is the
  non-interactive (CI) path; without a TTY and without the flag the gate returns
  `NonInteractive` and BLOCKS (exit 1) rather than hanging. Mirrors
  `pulp add --accept-license` in UX + storage shape. `--importer-cmd` has no
  registry entry, so `--importer-terms-text`/`--importer-terms-version` supply
  the body directly (tests + power users). `has_terms()==false` (no body) →
  the gate passes through transparently. `run_gate` takes injected `GateIo`
  (in/out/interactive) + a `now_utc` string so it unit-tests deterministically
  without a real TTY or clock.
- **Provenance PR-check is `tools/scripts/check_import_provenance.py`** (neutral,
  vendor-free), the audit that a migrated project landing in a PR was produced
  independent: marker present + well-formed, valid per-file `provenance` values,
  and no framework-source marker in any file the marker labels `generated`/`stub`
  (`copied-user-file` is exempt). The content denylist is DATA from the
  known-frameworks index (`$PULP_KNOWN_FRAMEWORKS` or `tools/import/`); with no
  index the structural checks still run and the scan reports as skipped. Wired
  into `gates.sh` as an **opt-in** lane (`PULP_IMPORT_PROVENANCE_DIRS`) so it's a
  no-op for normal Pulp-repo pushes and only fires on a PR that lands a scaffold.

### `pulp import install <url>` / `uninstall <id>` — URL-driven importer install

`tools/cli/importer_git_install.{hpp,cpp}` (namespace `pulp::cli::import_install`)
is the install path an importer add-on actually reaches in practice: cloned from
a git URL, not resolved from the shipped registry. `cmd_import.cpp` dispatches
`install`/`uninstall` as the first token (a different arg shape from the
detect/inspect/emit verbs). This is DISTINCT from `pulp tool install <importer>`
below (registry entry + per-platform sha256-pinned artifact) — same install tree
(`~/.pulp/tools/<id>/`) and record dir (`~/.pulp/importers/`), different source.

Gotchas / invariants when touching this surface:

- **Everything the SDK learns comes from the CLONED repo, never a shipped
  registry.** `install_from_git` runs `git clone --depth 1 <url>` with the user's
  own git (so a private repo works iff they can clone it), then reads `tool.json`
  (`parse_tool_manifest`: `id`, `category=="importer"`, `spi_min/max`,
  `terms_version`, `terms_file`, `pinned_version`) and the terms body from the
  repo's `terms_file`. There is no shipped `tool.json`, no artifact, no sha256.
- **PRIVACY INVARIANT — a failed fetch must leak nothing.** On clone failure the
  SDK-authored `error` is a single fixed URL-agnostic string ("could not fetch
  importer from the provided URL"); git's own words go in a SEPARATE `git_output`
  field (surfaced verbatim so a human sees the real reason, but it is git's claim,
  not the SDK's). The SDK must NEVER state/infer/record whether a repo exists or
  is public/private — a user with access and one without get identical
  SDK-authored text. `test_cli_import_install.cpp` asserts two different
  unreachable URLs produce byte-identical `error` and that it contains none of
  `private`/`public`/`exists`/`not found`/`permission`. Keep the `Fetch` stage
  URL-agnostic; only the LATER stages (which run after a successful clone) may
  reference repo contents.
- **The SPI-window + terms gates are REUSED, not re-implemented.** SPI enforcement
  goes through `tools::check_importer_compat` (the SDK speaks the degenerate
  `[kSpiVersion, kSpiVersion]` window); the accept-to-run gate is
  `import_terms::run_gate` against `acceptance_store_path()`. `--accept-importer-terms`
  is the CI path; `--force` reinstalls over an up-to-date record. Uninstall reuses
  `tools::uninstall_importer(id)`. The clone is staged under `tools_dir()/.staging`
  (same filesystem → atomic rename into place) and removed on any pre-placement
  failure, so a declined terms gate or bad manifest leaves nothing behind.
- **Tests clone a REAL local git repo** (git-init a temp dir with `tool.json` +
  `TERMS.md`), so the git path itself is exercised with no network. Terms IO is
  injected via `GateIo`. Keep this file (and the test) vendor-free — it is under
  the `pulp-test-cli-import*` neutrality scan.

### `pulp tool install <importer>` — importer add-on packaging

The install-side contract for framework-importer add-ons lives in
`tools/cli/importer_install.{cpp}` (declarations in `tool_registry.hpp`).
`pulp tool install <importer>` and the `pulp add <importer>` alias both route
through it. User-facing contract: `docs/reference/framework-importer-packaging.md`.

Gotchas / invariants when touching this surface:

- **An importer is a tool-registry entry with `category: "importer"`.** The
  generic binary/python install path is untouched: `cmd_tool`'s `install`/
  `uninstall` first call `handle_importer_install` / `handle_importer_uninstall`,
  which return `std::nullopt` for non-importers so the generic path still runs.
  `try_add_importer_alias` is the `pulp add` entry — it only fires when the id
  resolves to an importer in `tools/packages/tool-registry.json`.
- **Three install gates, in order, and they fail/refuse — never warn-and-proceed:**
  (1) version window — `check_importer_compat` requires the running SDK in
  `[sdk_min, sdk_max]` AND the importer's `[spi_min, spi_max]` to overlap the
  SDK's import-SPI window; (2) sha256 — the fetched/`--from` archive must match
  the registry `sha256`; (3) skill + record. Keep the messages actionable
  (`upgrade Pulp` vs `upgrade the importer`, `refusing to install`).
- **SHA-256 is hand-rolled in `importer_install.cpp`, on purpose.** It avoids
  linking mbedTLS into the lightweight `pulp-test-cli-*` targets (which only link
  `pulp::platform`). It's validated against FIPS-180-4 known vectors in
  `test_cli_importer_install.cpp` — if you touch the digest, those vectors are
  the guard. Do NOT swap it for `pulp::runtime::sha256_hex` without also adding
  the runtime link to every test target that compiles `importer_install.cpp`.
- **The SDK version reaches the dispatch via env-var-then-header.** `host_sdk_version()`
  reads `PULP_SDK_VERSION` (tests set it to drive the window check) and falls
  back to `PULP_SDK_VERSION_GENERATED` from `<pulp_version_gen.h>`, included via
  `#if __has_include` so unit-test targets (no generated header) still compile.
  The pure functions (`install_importer`, `check_importer_compat`) take the SDK
  version + SPI bounds as PARAMETERS — keep them parameterized so they stay
  testable without globals.
- **Skills install to `~/.agents/skills/<skill_name>/` honoring `$PULP_HOME`.**
  `skills_dir()` maps `$PULP_HOME` → `$PULP_HOME/agents/skills` (tests rely on
  this); without it, the real `~/.agents/skills`. Records go under
  `pulp_home()/importers/<id>.json`. Uninstall recovers the skill dir name from
  the record's `skill_path` so it removes the right directory even if the
  registry entry changed.
- **`--from <path|file://>` is importer-only.** Both `pulp tool install` and
  `pulp add` reject `--from` for non-importers. It's the offline/test source —
  the checksum + version gates still apply, so a mock local package with a known
  sha is the unit-test vehicle (build one with `tar -czf`, hash it with
  `sha256_file_hex`, feed it back into the descriptor).
- **Producer side is NOT decided in code.** Artifact build/hosting/pinning, the
  bundled-libclang choice, and signing/notarization are maintainer decisions
  documented (as open questions) in `docs/reference/framework-importer-packaging.md`.
  The CLI consumes the contract; don't bake a hosting URL, an LLVM pin, or a
  signing identity into the SDK.
- **Two test targets compile `tool_registry.cpp`.** `tool_registry.cpp` now
  references `importer_install.cpp` + `import_spi.cpp` symbols, so BOTH
  `pulp-test-cli-tool-registry` and `pulp-test-cli-importer-install` link all
  three TUs. Adding a symbol used by `cmd_tool` means updating both targets.

### `pulp tool install` — bare binaries vs archives, and the verified-fetcher lane

The generic `binary_download` path in `install_binary_tool` (`tool_registry.cpp`)
assumes an **archive**: with no `archive_format` it defaults the download
extension to `.tar.xz` and runs `extract_archive`. A **bare** binary source (no
`archive_format`, e.g. Perfetto's `trace_processor_shell`) would fail there
("cannot extract" on a raw Mach-O/ELF) — and this path never verifies a SHA
(the `sha256` field is read but unused). So a bare-binary tool is installed
**only** by its own SHA-256-verified fetcher, never this generic path:

- `install_binary_tool` **skips** any source with an empty `archive_format`
  (returns ok, installs nothing) so an `--all` sweep reaching it via `pulp-cpp`
  doesn't error. The Rust front-end owns the real install: `cmd/tool.rs`
  short-circuits `install`/`update <id>` to the verified fetcher, and its
  `install --all` pre-fetches the bare-binary tool so the delegated C++ sweep
  finds it already-present (C++ `locate_tool` searches `tools/<id>/`
  recursively) and skips it.
- trace-processor is the live example: pins + fetch live in
  `experimental/pulp-rs/src/cmd/trace_fetch.rs`; `pulp trace fetch` and
  `pulp tool install trace-processor` share that code. If you add another bare
  binary, give it a verified fetcher — don't rely on the generic path.

### `pulp tool info` — Rust/C++ parity

`pulp-cpp tool info <tool-id> [--json]` prints the same descriptor metadata
that installer add-on workflows need when deciding whether a registry entry is
a machine-scoped tool add-on, importer package, or legacy validator. The Rust
front-end owns `pulp tool` dispatch for installed users, so adding descriptor
fields or subcommands to `tool_registry.cpp` must be mirrored in
`experimental/pulp-rs/src/tool_registry.rs` and
`experimental/pulp-rs/src/cmd/tool.rs`; otherwise Rust `pulp tool <subcommand>`
can reject a command that the C++ delegate and tests already support.
Keep managed-install layout parity here too: C++ npm-package tools install
under `$PULP_HOME/tools/npm-packages/<id>/run.{sh,bat}`, so Rust
`locate_tool` and `uninstall_tool` must check/remove that wrapper directory
alongside binary-download and python-env installs. Otherwise Rust-native
`pulp tool info`, `path`, `run`, `doctor`, and `uninstall` can disagree with
tools installed by the delegated C++ install path.
The targeted `pulp tool doctor <id> [--run]` surface is part of that same
contract: `--run` executes the resolved tool path with no forwarded arguments
and returns its exit code. For `npm_package` tools, that path is the
`run.{sh,bat}` wrapper smoke check.

### Every added `managed_by_pulp` tool must be user-updatable + overridable

**Convention (hard rule for the opt-in tool lane, NOT for shipped-by-default
deps like Skia/Dawn):** when you register a `managed_by_pulp` tool in
`tools/packages/tool-registry.json`, users must be able to update it and pin
their own version **without waiting for Pulp to bump the committed pin**. This
is what `pulp tool update` + the version-override tiers provide, and it is
enforced — do not add a managed tool that lacks it.

- **Declare a non-empty `pinned_version`.** It is the anchor the update/override
  path keys off. `tools/packages/validate_registry.py`'s
  `validate_tool_registry` fails the build if any `managed_by_pulp` tool ships
  without one (covered by `tools/packages/test_package_validation_tools.py`).
- **`pulp tool update <id> [--version <v>]`** lives in
  `experimental/pulp-rs/src/cmd/tool.rs`. Bare `update` re-installs at the
  registry pin and clears any prior user override; `--version <v>` re-installs
  at an explicit version and records a durable override. The archive re-fetch
  delegates to `pulp-cpp tool install <id> --force` (Rust can't extract
  archives), forwarding the resolved version via env — the override file is the
  cross-language source of truth.
- **Override precedence** (highest first, in `experimental/pulp-rs/src/tool_version.rs`):
  `PULP_TOOL_<ID>_VERSION` env var → `$PULP_HOME/tool-overrides.json` (durable;
  what `--version` writes) → registry `pinned_version`. `pulp tool info`
  surfaces the **active version** and its **source** (text + `--json` as
  `active_version` / `active_version_source`), so it is always explicit which
  version is in effect and why.
- **When you add a managed tool, touch (same PR):** the registry entry (with
  `pinned_version`), and — if you extend the update/override surface itself —
  `tool.rs` + `tool_version.rs` + their tests, `docs/status/cli-commands.yaml`
  (`tool` subcommands), `docs/reference/cli.md#tool`, and
  `docs/reference/extending-pulp.md`. The full convention lives in
  [extending-pulp.md](../../../docs/reference/extending-pulp.md#every-added-tool-must-be-user-updatable-and-overridable).

### `pulp tool install <in-tree python tool>` — `source_dir` install

A Python tool that lives **inside this repo** (not on PyPI) registers as a
normal `python_pip` entry but adds two descriptor fields:

- `source_dir` — repo-relative package dir (with a `pyproject.toml`), e.g.
  `tools/audio/quality-lab`. When set, `install_python_tool` pip-installs that
  directory (resolved via `repo_root_from_registry(find_tool_registry_path())`)
  instead of `<pip_package>==<version>`. This mirrors the repo-local
  `npm_package` precedent.
- `module` — the `python -m <module>` the run wrapper invokes (e.g.
  `quality_lab.cli`); defaults to `pip_package` for classic PyPI tools.

The managed venv still lands under `$PULP_HOME/tools/python-envs/<id>/`, so
`locate_tool` / `uninstall_tool` need no change. The tool's `pyproject.toml`
owns its dependency list (mirror `requirements.txt`). Per the parity rule
above, both new fields are also declared in `experimental/pulp-rs/src/tool_registry.rs`
(serde `#[serde(default)]`, ignored on the delegated install path) so `pulp
tool info`/`list` round-trip them. First user: `audio-quality-lab`.

The venv directory alone is not an installed-version proof. On a non-forced
install, reuse it only when the run wrapper exists and the adjacent
`manifest.json` records the descriptor's current `pinned_version`. A missing or
stale manifest must enter the reinstall path; never echo the registry pin as
`installed_version` for old bytes. `test_cli_tool_registry.cpp` pins both the
current-manifest reuse and stale-manifest refusal/reinstall attempt.

### Remove/uninstall commands name what they deleted

Every extend-surface removal (`pulp tool uninstall`, `pulp kit remove`, `pulp
content remove`, `pulp add --remove`) closes on an OK line that **names what it
removed**, not just the id — this is the shared extend-surface lifecycle
contract (see `docs/reference/extending-pulp.md`). `tool uninstall` prints
`(removed <path>)` from the returned `PathBuf`; `content remove` mirrors it with
the deleted content-pack path; `kit remove` deletes a *set* of lock-recorded
files, so it names the count instead (`(removed N files)`). When you add or
change a removal command, keep the OK line honest — echo the concrete path (or
count, for multi-file removals) the command actually deleted, and assert it in
the command's test via `capture_stdout_for` so "it names what it removed" is
proven, not assumed.

### Package suggestion and analyzer metadata commands

Package search/suggestion code (`tools/cli/package_commands_search.cpp`) is a
user-facing CLI surface even when the change is "just output shaping." Keep the
plain-text and `--format json` lanes semantically aligned:

- JSON output must escape strings through the shared helper, not by hand-writing
  raw descriptor fields into JSON.
- `pulp suggest` filters license-gated packages by default; the
  `--include-license-gated` flag is the explicit inspection path for packages
  whose license is rejected or needs review. When changing this lane, keep the
  omission counts and human hints in sync with JSON fields so automation and
  terminal output tell the same story.
- Analyzer descriptor plumbing in `package_analyzer_descriptors.{hpp,cpp}` is
  metadata-only. It maps package `provides` tokens into
  `pulp::audio::AnalyzerDescriptor` records for UI/control-thread discovery.
  It must not install packages, fetch network state, launch tools, or enter
  realtime paths. If a new analyzer capability token lands in package metadata,
  update the mapping, CLI build list, package command tests, and any package
  docs/skills that describe discoverable analyzer providers in the same PR.

### Binary subcommand delegation

`BinaryCommand` entries in `tools/cli/pulp_cli.cpp` delegate to helper binaries
inside the active build tree, e.g. `pulp import-design` launches
`tools/import-design/pulp-import-design`. Do not hard-code `build/` for these
lookups: CI uses matrix-scoped directories such as `build-linux`,
`build-macos`, and `build-windows`, and self-hosted macOS can mask mistakes
with stale warm `build/` artifacts. Resolve helpers from the running CLI's
sibling build tree first, honor `PULP_BUILD_DIR` when present, and keep
`test/test_cli_shellout.cpp` subprocess-output `INFO(...)` diagnostics so
future failures show the delegated binary's stderr.

On multi-config generators (MSVC / Visual Studio), the helper executable lives
under the configuration directory, e.g.
`build-windows/tools/import-design/Release/pulp-import-design.exe`, while the
delegated relative path remains `tools/import-design/pulp-import-design`.
Candidate lookup must therefore check both the direct single-config path and
`Release` / `RelWithDebInfo` / `Debug` / `MinSizeRel` subdirectories, preferring
the config inferred from the running `pulp-cpp` path when it is itself under
`tools/cli/<config>/`. Add or keep a focused `delegate_to_build_binary` test
that asserts the missing-helper diagnostic includes a `Release` candidate; a
macOS/Linux single-config build will otherwise miss this Windows-only failure
mode.

**Cwd independence (2026-05-14):** `delegate_to_build_binary` in
`tools/cli/cli_delegate.cpp` MUST NOT require `cwd` to be inside a Pulp
project to find a delegate. Sibling helpers live next to the CLI binary
itself, so the argv[0]-relative resolution path is authoritative and
project-root is a fallback. The original `require_project_root()` gate
broke `cd /tmp && pulp import-design --from claude --file ~/x.html` for
no good reason — a first-time user shouldn't need to `cd` into a pulp
checkout just to translate a design file with absolute paths. When the
delegate truly is missing, the error message lists every candidate path
that was tried and gives the exact `cmake --build` line to remediate;
do not regress to "Run `pulp build` first" — that's misleading if the
top-level target doesn't depend on the missing helper.

**Delegated exit codes must be decoded (2026-06-02):** `run()` in
`tools/cli/cli_common.cpp` returns `std::system`, which on POSIX is a
*waitpid status*, NOT the child exit code — a child exit of 2 comes back
as `0x200`, and propagating it as the CLI's own exit code truncates to 0
(`& 0xFF`). That silently turned delegated failures into success: e.g.
`pulp import-design --export-tokens --format bogus` (which the helper
exits 2 for) read as exit 0 through `pulp-cpp`. `run()` now routes through
`decode_system_status()` (WIFEXITED/WEXITSTATUS on POSIX, raw on Windows,
128+signal for signalled children); the spinner-runner does the same.
Any new `std::system` call that feeds an exit code MUST decode it the same
way. Covered by `pulp delegates a non-zero child exit code intact` in
`test/test_cli_shellout.cpp` (which runs against `pulp-cpp`, the delegate).

**Prefer `pulp::platform::exec` over `std::system` for quoted-path shell-outs
on Windows (2026-06-14):** `std::system(cmd)` runs `cmd.exe /c <cmd>`. When
`<cmd>` *starts with* a quoted path **and** contains further quotes (e.g. quoted
arguments and a quoted redirect target — the common shape `"C:\tool.exe"
--output "C:\out" > "C:\log" 2>&1`), `cmd /c` mis-parses it and aborts with
*"The filename, directory name, or volume label syntax is incorrect"* before
running anything — so the tool never launches and no output/redirect file is
created. Reproduced against a real Windows host through the CRT `system()`. The
robust fix is to **not go through the shell at all**: spawn the tool with
`pulp::platform::exec(program, args_vector, timeout_ms)`, which passes an argv
array straight to the process (no `cmd`, no quote parsing). `pulp kit verify
--execute-screenshots` (`maybe_execute_screenshot_profile` in
`tools/cli/kit_profile_verification.cpp`) hit this. It now uses `exec()` for both the
direct-`.exe` path and the `.cmd`/`.bat` path (`exec("cmd", {"/C", shell_command})`).
Where the UI comes from Vellum (`PULP_CLI_VIEW_CAPTURE=0`) that function is
compiled down to a typed `capability-unavailable` profile issue instead.
If you must use `std::system` (e.g. you genuinely need shell features) and the
command begins with a quoted path, wrap the ENTIRE command in one extra pair of
double quotes (`command = "\"" + command + "\"";`) so `cmd` strips exactly that
pair and runs the remainder verbatim. `popen` has the same rule: `exec_output`
adds the pair itself (`shell_command_line` in `tools/cli/shell_quote.cpp`), so
pass it the plain command.

**Binary-command delegation must bypass `cmd.exe` on Windows (2026-08-02):**
`delegate_to_build_binary` forwards user-controlled arguments, including URLs
and design data whose `%`, `&`, `|`, or literal quotes must survive byte-for-byte.
The outer-quote workaround above fixes `cmd /c`'s leading-quote rule, but it does
not stop percent expansion or make CRT quoting safe from shell metacharacters.
Launch the resolved helper with `CreateProcess` and the existing CRT-correct
`shell_quote` output as its command line. Preserve transparent delegation by
duplicating each valid parent standard handle as inheritable; substitute an
inheritable `NUL` handle independently for a missing stdin, stdout, or stderr.
Do not replace this with `runtime::run_process`: that helper captures unbounded
output until the child exits, regressing streaming and parent memory use. The
shell-out coverage pins both the release-smoke `import-design --help` invocation
and a literal `%PULP_DELEGATE_EXPAND%` argument so a return to `cmd.exe` fails.

**Close a file before you replace it.** Windows refuses to rename onto a file
that is still open, even when only this process has it open. An `std::ifstream`
holds the file until it is destroyed or closed, so call `close()` before
`std::filesystem::rename` puts the new version in its place. macOS and Linux
accept the rename, so only a Windows run shows the mistake.

### A CLI subcommand that renders shells out to `pulp-screenshot`

`pulp design gallery` renders each tagged card by spawning the sibling
`pulp-screenshot` binary rather than linking Skia/Dawn into the CLI process —
the CLI stays GPU-free and testable, and the render tool owns the backend. Two
conventions apply to any subcommand that does this:

- **Locate the sibling next to the CLI first**, then under `<root>/build/tools/
  screenshot`, and let the user override with an explicit `--screenshot <bin>`
  (mirrors `delegate_to_build_binary`'s cwd-independent search). If it is not
  found, fail with an actionable message or offer a `--no-render` inventory
  mode — never silently emit an artifact full of broken images.
- **Spawn with `pulp::platform::exec(bin, args_vector)`, not a shell string.**
  The command begins with a quoted path and carries quoted `--output`/`--script`
  args — the exact shape `std::system`'s `cmd /c` mis-parses on Windows (see the
  quoted-path note above). The argv array sidesteps the shell entirely and gives
  a `timed_out` flag for the render wall-clock cap.

The render output is content-hash cached: the PNG filename embeds
`gallery_content_hash(bytes)`, so an unchanged card at an unchanged viewport maps
to a file that already exists and is skipped. Keep the pure card model
(`core/view/src/design_gallery.cpp`) free of filesystem/render concerns — the CLI
owns the walk, the cache, and the shell-out; the core only parses tags and
serializes the manifest/HTML.

### `pulp design` splits offline verbs from the live-tool launcher

`cmd_design.cpp` is only the verb dispatcher plus the live GPU design-tool
launcher (project discovery, build, watch loop, spawn). The nine pure-data
offline handlers — `lint`, `diff`, `compile`, `lint-adherence`, `record`,
`gallery`, `handoff`, `variants`, `tweak` — live in `cmd_design_subcommands.cpp`
behind the `pulp::cli::design` namespace, declared in
`cmd_design_subcommands.hpp`. To add a new offline `pulp design <verb>`: add the
`run_<verb>` handler (and its private helpers) to `cmd_design_subcommands.cpp`,
declare `run_<verb>` in the header, and wire one `args[0] == "<verb>"` branch in
the `cmd_design` dispatcher. Handlers must not open a window; they read/write
files and call the design cores in `core/view`. Keep helpers namespace-local so
they stay implementation-private.

### Numeric CLI flags

For count-like flags such as `pulp run --frames`, parsers should accept only
plain non-negative decimal digits and reject a leading `+`. C++ `from_chars`
acceptance varies by implementation for signed prefixes, and the Rust-facing
CLI surface should stay deterministic across platforms. Add regression tests
for boundary spelling when changing these parsers.

`pulp run` forwards each launcher flag two ways — as argv AND as an env var —
so the standalone host picks up whichever it reads. When adding a flag here
(`cmd_run_parse.cpp` parses into `ParseRunResult`; `cmd_run.cpp` exports the
env var + builds argv via `assemble_launch_args`), wire BOTH and add the flag
to the `print_help` text plus the `pulp run --help` shellout assertion in
`test_cli_shellout.cpp` and the parser test in `test_cli_run_options.cpp`.
The Audio Inspector flags follow this shape: `--audio-inspector` →
`PULP_AUDIO_INSPECTOR=1` (does NOT imply headless); `--audio-probe-json <path>`
→ `PULP_AUDIO_PROBE_JSON=<path>` (implies headless, like `--screenshot`);
`--audio-scope-json <path>` → `PULP_AUDIO_SCOPE_JSON=<path>` (+ window/trigger/
channel); `--audio-capture-wav <file>` → `PULP_AUDIO_CAPTURE_WAV=<file>` (+
`--audio-capture-frames` → `PULP_AUDIO_CAPTURE_WAV_FRAMES`), which dumps the live
output ring to a WAV for `pulp audio validate`, implies headless, and shares the
single capture FIFO with `--audio-inspector` / `--audio-scope-json` (the three
are mutually exclusive at parse time). A bare `--audio-probe-json` /
`--audio-scope-json` / `--audio-capture-wav` run is headless but must NOT
auto-assign a default screenshot PNG path — guard the headless-default branch on
all three being empty. See `docs/guides/audio-inspector.md`.

The live window also reads display-only waveform env vars:
`PULP_AUDIO_INSPECTOR_TRIGGER=rising-zero`, `PULP_AUDIO_INSPECTOR_GRID=0`, and
`PULP_AUDIO_INSPECTOR_SCALE=<n>`. These are not CLI parse flags and do not
change the probe JSON or audio path.

Headless here means "no visible UI", not "no system audio". `pulp run` still
launches a standalone host and may activate the live audio device, including the
`--audio-probe-json` path. Keep the pre-launch stderr notice wired in
`cmd_run.cpp`, keep `PULP_RUN_AUDIO_NOTICE=0` as the explicit quiet-automation
escape hatch, and prefer Audio Doctor / `HeadlessHost` for no-speaker tests.

### Import-design artifact flags

`pulp import-design --output <path>` is the destination for the primary
artifact, not an artifact-kind selector. Keep sidecar anchoring tied to
`--output` while using `--emit {js|ir-json|cpp|swiftui}` for the primary artifact
vocabulary. Accepted import-design artifact or runtime values must stay aligned
across `pulp_import_design.cpp`, `docs/reference/cli.md`,
`docs/reference/design-import.md`, `docs/status/cli-commands.yaml`, and the
import-design skill.

`--emit swiftui` (baked SwiftUI, Workstream B1) is a fourth lowering parallel to
`cpp` — baked-only, mirroring cpp's enum/parse/validation/dispatch in
`pulp_import_design.cpp` (`generate_pulp_swift`). Its sidecars are per-view —
`<RootView>.swift` + a `<RootView>Theme.swift` + `<RootView>.bindings.json` — so
two imports never collide on a shared theme. `--screenshot-backend {skia|coregraphics}`
selects the `--validate` render backend (default skia, the faithful path that
composites file-backed images; see the `screenshot` skill).

`--format` is a separate axis from `--emit`: it picks the **token file** format,
not the primary artifact kind. Values are `w3c` (default, DTCG JSON),
`css-variables` (CSS custom properties; base → `:root`, `.dark`-suffixed modes →
`@media (prefers-color-scheme: dark)`; sidecar default flips from `tokens.json`
to `theme.css`), and the `tailwind`/`json-tailwind`/`css-tailwind` variants.
Token dispatch is exhaustive on purpose: an unknown `--format` exits 2, and the
Tailwind variants are gated to `--from designmd` (they re-parse DESIGN.md for
section context) — on `--export-tokens` or any non-designmd source they exit 2
rather than silently emitting W3C under the requested name (generalizing them is
Workstream A2). Keep `--format` values aligned across `pulp_import_design.cpp`,
the help text, `docs/reference/design-import.md`, and the import-design skill.

For `--emit ir-json`, asset-manifest flags are part of that same synced surface:
`--allow-network-fetch`, `--asset-cache`, `--asset-timeout-ms`, and repeated
`--asset-hash <uri=sha256>`. Keep their help text, YAML manifest rows, reference
docs, and import-design skill text in lockstep. Network asset fetching must
remain explicit opt-in; default JS emission should not fail just because an IR
asset reference points at HTTP(S).

`--mode baked` is implemented for `--emit ir-json` and `--emit cpp`; `cpp`
requires baked mode. `--mode live` remains the default and `--from jsx --mode
live --emit js` writes the precompiled bundle verbatim. Because that path does
not parse or render the bundle, it must reject `--validate`, `--reference`,
`--diff`, and `--debug` with a clear usage error rather than silently bypassing
shared post-processing. When changing this lane, keep the CLI help,
`docs/status/cli-commands.yaml`,
`docs/reference/cli.md`, `docs/reference/design-import.md`, and the
import-design skill aligned. The JSX baked snapshot policy is
`--snapshot-semantics {fail|warn|accept}`: `fail` rejects dynamic APIs by
default, `warn` proceeds with a structured diagnostic, and `accept` proceeds
silently.

The shipped import-design default is `--mode live --emit js`. User preference
overrides belong in the existing config surface as
`import_design.default_mode` (`live|baked`) and `import_design.default_emit`
(`js|ir-json|cpp`), with `PULP_IMPORT_DESIGN_DEFAULT_MODE` /
`PULP_IMPORT_DESIGN_DEFAULT_EMIT` as one-environment overrides. Keep C++ and
Rust `pulp config`, `pulp status`, the import-design helper, docs, slash
commands, and the MCP status output aligned whenever these keys change. If
only `default_mode=baked` is configured, `ir-json` is implied.

**Adding a `pulp config` key:** `cmd_config.cpp` allow-lists every key in three
places — `is_allowed_key`, `validate_value`, and the `list` dump (plus the
`usage()` help text). Add the key to all of them or `set` rejects it / `list`
omits it. Example: `[claude] send_user_file` (`on|off`, default `on`) gates the
plugin's `SessionStart` hook (`hooks/scripts/inject-claude-prefs.sh`) that tells
the agent to surface image/file artifacts via `SendUserFile`. A config-only key
needs no `cli-commands.yaml` subcommand entry (it's not a new command), but do
update the command `summary` there + `docs/reference/cli.md#config` + a
`test_cli_shellout.cpp` get/set/validate case. Reading config from a hook (bash)
means a small TOML scan — scope the read to the right `[section]` so a same-named
key in another table can't flip it.

**Sidecar output anchoring:** when a CLI command takes `--output
<path>/main.ext` and also emits sidecar artifacts (e.g.
`pulp import-design` writes `bridge_handlers.cpp`, `classnames.json`,
`tokens.json` alongside `ui.js`), the sidecars MUST default to the same
directory as `--output` — not cwd. Track an `_explicit` bool per sidecar
flag and only derive the anchored path when the user didn't set it.
Scattering sidecars to cwd is a first-user trap (we hit it 2026-05-14
during a `cd /tmp` reimport demo). Test the default-anchored path AND
the explicit-override path so regressions surface.

### Adding a new value to an enum-like flag (e.g., `--from <source>`)

When extending a flag that takes one of a fixed set of values
(`pulp import-design --from {figma,stitch,v0,pencil,claude,...}`,
`pulp validate --target {auval,clap-validator,pluginval,...}`, etc.),
all four surfaces have to land in the same PR or the skill-sync gate
trips:

1. The CLI source switch (`tools/import-design/pulp_import_design.cpp`,
   etc.) — accept the new value in the parser **and** the dispatch.
2. The slash command file under `.claude/commands/` — usage block,
   examples, and any "when to detect this" notes.
3. The matching topical `.agents/skills/*/SKILL.md` — same prose,
   kept in sync so the agent's pre-context matches what the slash
   command says.
4. The path map (`tools/scripts/skill_path_map.json`) — add the new
   header/source paths if the new source brings new C++ files.

Reason this gets called out: editing `.claude/commands/<name>.md` maps
to the **`cli-maintenance`** skill (because the path map owns
`.claude/commands/**`), not to the topical skill. So a diff that
updates the slash command + the topical skill but leaves
cli-maintenance untouched still trips skill-sync. Keep this section
present so the gate stays satisfiable by the topical edit alone.
`--from claude` is the worked example.

### Adding a credential flag backed by an env-file (`pulp ship notarize` pattern)

When a CLI command needs to consume a credential the user wants to
persist outside `~/.pulp/config.toml` (e.g. App Store Connect API key,
ASIO licence file, S3 access keys), follow the lane established for
`pulp ship notarize --api-key/--api-key-id/--api-issuer`:

1. **Parser** in `tools/cli/notary_env.{hpp,cpp}` (or a sibling file).
   Hand-roll a tiny bash-style `KEY=VALUE` parser. Support `# comments`,
   blank lines, `"double quoted"` (with `$HOME` expansion) and
   `'single quoted'` (literal) values, `export KEY=val` prefix, and
   trailing ` # inline comment` on bare values. Keep it stdlib-only so
   the unit test can link it directly without dragging `pulp::runtime`
   into the test binary.
2. **Resolver** with a pluggable `getenv` lambda. Layer **CLI flag >
   env var > parsed file > config.toml**, and record the source of
   each value (`"cli"` / `"env"` / `"file"`) so the CLI can print
   diagnostics like `key-id: ABC (from file)`. Cred path values must
   be redacted to the trailing filename (`…/AuthKey_X.p8`) — never log
   the secret material itself.
3. **Default path**: `$HOME/.config/pulp/secrets/<name>.env`,
   overridable via `PULP_<NAME>_ENV` env var and a `--env-file <path>`
   flag (the env var is the test hook; the flag is for CI sandboxes).
4. **`--dry-run`** that short-circuits before the real side effect and
   prints the assembled subprocess argv. Lets the shell-out test
   verify resolution without touching the external service.
5. **Test layers**: a pure-stdlib unit test for the parser + resolver
   (compiled directly against the source, no `pulp::runtime` link),
   plus shell-out cases in `test/test_cli_*_shellout.cpp` covering
   `--dry-run` with CLI flags, with an env file, with CLI overriding
   env file, and the no-creds error path.
6. **Skill + doc updates**: extend the topical SKILL.md (here,
   `ship/SKILL.md`) with the resolution precedence table, and add the
   new flags to `docs/reference/cli.md` + `docs/status/cli-commands.yaml`.

Reference implementation: PR landing `feature/asc-notary-key-flow`
(2026-05-26). Files: `tools/cli/notary_env.{hpp,cpp}`,
`tools/cli/cmd_ship.cpp` (`notarize` block), `test/test_notary_env.cpp`,
`test/test_cli_ship_shellout.cpp` ASC-key cases.

### A subcommand that orchestrates other subcommands (`pulp ship share`)

`cmd_ship` calls itself recursively (`cmd_ship({"notarize", "--path", ...})`)
to compose stages — `share` and `release` both reuse the `notarize` handler's
credential-resolution chain rather than duplicating it. When you add a flag
like `--path` to a leaf subcommand, any orchestrating subcommand can thread it
through for free. Conventions that kept this testable without Apple creds:

- Add a `--dry-run` to orchestrators (`share`) that prints the plan and returns
  0 before any `codesign`/`notarytool`/`spctl` call — shellout tests assert the
  plan text. Mirror the existing `notarize --dry-run` / `auv3-xcodeproj
  --dry-run` pattern.
- Put guard rails (input not found, unsupported extension, missing identity)
  *before* the side-effecting work so they're exercised by credential-free
  shellout tests.
- Keep accepted orchestrator flags discoverable across `cmd_ship` help/usage,
  `docs/reference/cli.md`, `docs/status/cli-commands.yaml`, topical skill text,
  and parser-error shellout coverage. The `share` path accepts `--output` and
  `--entitlements` in addition to credentials/dry-run; if either changes,
  update all surfaces together.
- For `pulp ship sign --path`, describe the argument as an explicit desktop
  artifact rather than an Apple-only `.app`/`.dmg`/bundle set. The same CLI
  primitive dispatches to macOS `codesign` or Windows `signtool`; `.pkg`
  installers are intentionally rejected because `package` signs them at
  creation time.
- A subcommand of `ship` does NOT need its own top-level slash command or a
  `commands` top-level entry — it lives under the `ship` entry's `subcommands`
  in `cli-commands.yaml` and the `/ship` slash command. `cli_sync_check.py`
  only diffs top-level commands, so a new ship subcommand won't show there;
  keep the `ship` subcommand list in `cli-commands.yaml` current by hand.

Reference: `feature/ship-oneoff-notarize` (2026-06-01). Files:
`tools/cli/cmd_ship.cpp` (`sign --path`, `notarize --path`, `release` artifact
selection, `share`), `test/test_cli_ship_shellout.cpp` `[oneoff]` cases,
`.claude/commands/ship.md`, `.agents/skills/ship/SKILL.md`.

### SDK build disables dev authoring features (§6a)

`cli_sdk.cpp`'s release configure passes
`-DPULP_ENABLE_AUDIO_PROBES=OFF` **and** `-DPULP_ENABLE_INSPECTOR=OFF`. The
scaffolded project templates (`tools/templates/.../build.gradle.kts.template`)
mirror this. These flags disable their guarded behavior; they do not by
themselves prove archive stripping, unlinkage, or endpoint reachability.

Keep the two flags together when editing the SDK configure command. A developer
can re-enable the guarded inspector components with
`-DPULP_ENABLE_INSPECTOR=ON`, but that still does not create a product runtime
endpoint. Endpoint composition belongs to the canonical capability-control
replacement.
The standalone `pulp` CLI and the MCP server (`tools/mcp/pulp_mcp.cpp`) are
**separate binaries** — not compiled into a plugin — so this flag never strips
them; bundling them alongside a plugin distribution is a packaging choice.

The SDK build also passes `-DPULP_ENABLE_DESIGN_IMPORT=OFF`, which strips the
design-import authoring cluster (importers, codegen, `lock_to_source`,
`jsx_lock`, `token_lock`, runtime design-import) from shipped plugins. The
runtime W3C token pair (`importDesignTokens` / `exportDesignTokens`, via
`core/view/src/w3c_tokens.cpp`) stays compiled; `WidgetBridge::install_runtime_import_handlers()`
becomes a no-op stub. Keep all three feature-configuration flags (audio-probes /
inspector / design-import) together in the SDK configure command. Building the test suite
requires `PULP_ENABLE_DESIGN_IMPORT=ON` (the CMake gate hard-errors otherwise);
a stripped build uses `PULP_BUILD_TESTS=OFF`.

## Removing a CLI Command

- [ ] Remove from `cmd_*.cpp` and command table in `pulp_cli.cpp`
- [ ] Remove from `cli_common.hpp` declarations
- [ ] Remove from `CMakeLists.txt`
- [ ] Remove from `cli-commands.yaml`
- [ ] Remove slash command if it exists
- [ ] Remove from `docs/reference/cli.md`
- [ ] Search all skills: `grep -r "pulp <name>" .agents/skills/`
- [ ] Search CLAUDE.md
- [ ] Run sync check

## `pulp create` templates: a placeholder or file has four owners

A `{{VAR}}` placeholder or a new template file must be known in four places,
and missing any one fails somewhere different:

- `tools/cli/cmd_create.cpp` (the substitution map and the file-rename map) and
  `experimental/pulp-rs/src/cmd/create.rs` (the same two maps for the Rust
  front end). Missing one scaffolds a project with a literal `{{VAR}}` in it.
- `test/cmake/create_template_tests.cmake`, which expands the plugin templates
  at configure time and compiles them as `pulp-test-create-template-*`. An
  unknown placeholder fails the Pulp configure itself, with the name. A new
  source file must also be compiled there, or the template's test fails to
  link (the processor body moved into `processor.cpp.template` hit both).
- `tools/scripts/verify_create_templates.py` (`KNOWN_TEMPLATE_VARS` and the
  required-files list), which runs without a build.

The effect and instrument templates keep `process()` in their own source,
listed under `SOURCES`, and the generated test links `<target>_Core` rather
than compiling that source again. An edit to the processor body then
recompiles one object and relinks each format; when the body lived in the
header, every format's entry TU and the test recompiled it.

A `--ui vellum` view source belongs to the editor package, not the plug-in:
the CLIs emit it as `pulp_add_vellum_editor_package(... SOURCES "src/<name>_view.cpp")`,
which compiles it in each format target that links the package. Listed under
the plug-in's `SOURCES` it compiles in `<target>_Core`, which has no Vellum
include paths, and a real installed SDK fails on `vellum/value/param_model.hpp`.
The shell-out test caught this only after its fake Vellum headers moved off
Pulp's own include path; a fake reachable from every Pulp target proves
nothing about which target can see it.

An out-of-tree `pulp create --output <dir>` reads `tools/templates/standalone/`,
not `tools/templates/<type>/`. When a test or a control edits a template to
see what breaks, edit the standalone copy, or the run reads an unchanged file
and passes.

## The macOS CLI force-load list names implementation archives, not modules

`tools/cli/CMakeLists.txt` force-loads a fixed list of static archives into
`pulp-cli` on Apple, because helper objects that become needed while ld64 is
already scanning an archive are otherwise skipped and the installed CLI links
with undefined symbols. The list is of TARGETS, so when code the CLI uses moves
into its own archive the new target must join the list. The design importer is
the example: it left `pulp-view-core` for `pulp-design-import`, and only
force-loading `pulp-view-core` would no longer pull the importer's objects.
Guard each entry with `if(TARGET …)` (the importer target exists only with
`PULP_ENABLE_DESIGN_IMPORT=ON`).

## `pulp content` copies no links

`pulp::state::copy_content_pack_files` and `ContentSource`
(`core/content/src/content_copy.hpp`, included by relative path so it adds
no public header) are the one copy the CLI and `install_content_pack` share. It
refuses a symlink or a hard-linked file, because a hard link can name bytes
outside the pack, and on POSIX reads each file from the descriptor it checked
(the Windows branch still checks and copies by path); see the `content` skill.
Do not reintroduce a path-based `fs::copy_file` beside it.
`pulp content install` and `update` validate and publish through a
`pulp::state::ContentStage` in `Content/<plugin>/.pulp-content-staging` (see the
`content` skill): an archive is snapshotted before validation and only the
snapshot is extracted; a directory pack is copied and checked again; publication
is one exclusive rename on the destination's volume. A refused install or update
leaves the install, the index and a fresh data root untouched. A failed update
removes only a destination it published, restores only a version it moved
aside, and never rewrites the index. Never stage in another volume or directly
in the version tree, never fall back to copying into the public destination
when the rename fails, and keep every inventory reader skipping
`.pulp-content-*` entries at every level.

## Downloaded archives may not carry links

`extract_archive` (tool_registry.cpp) refuses a downloaded tool or importer
archive that holds anything but regular files and directories, or a member name
that is absolute or climbs out with `..` (the vellum#940 ruling: a later read of
a path inside the tree must not reach a file outside it). It checks twice:

- Before writing anything it lists the members (`tar -tf` / `tar -tvf`, or
  `unzip -Z1` / `unzip -Z`) and reads each type from the mode string's first
  character (`l` symlink, `h` hard link). A walk after extraction alone is too
  late: a link followed by a member beneath its name writes through the link
  while extracting. Both tars escape control characters, so one member is one
  line; zipinfo's two listings are matched name by name and a mismatch refuses.
- It then extracts into an owner-only `mkdtemp` sibling and walks the result
  without following links, refusing links, hard-linked files, FIFOs and
  devices.

The archive is snapshotted into the private staging directory first, so the
checksum, the member list and the extraction read the same bytes. An absent
destination takes the extracted tree by one exclusive rename; an existing one
is merged the way tar writes into a tree (directories merged and keep their
mode, files replaced, unnamed entries kept). The merge works only relative to
descriptors opened with `O_DIRECTORY|O_NOFOLLOW` (`fstatat`, `openat`,
`unlinkat`, and an atomic no-replace `renameat`: `renameatx_np(RENAME_EXCL)`
on macOS, `renameat2(RENAME_NOREPLACE)` through `syscall` on Linux, failing
closed where neither exists), so renaming a destination directory or swapping
one for a link mid-merge cannot redirect a write outside the tree. Windows
merges by path, best-effort against a concurrent writer. Pass `&error`
to get the reason. Report a path with `lexically_relative`: `fs::relative`
resolves the link being reported. The extractors run with argument vectors,
never through `/bin/sh -c`, and a relative zip path gets `./` so `unzip` cannot
read it as an option. macOS `unzip` and bsdtar refuse some escapes by
themselves, so a test must assert the member-list reason, not only that the
archive was refused. `importer_install` reads `skill_source` only as a relative
path with no root name, no root directory and no `..`, through
`read_regular_file_beneath`: every component is opened beneath the package
root without following a link, and the type, link count and bytes all come
from the one opened descriptor.

## `$PULP_HOME/cache` holds directories, not only files

Other tools write there too: the browser-capture probe keeps a directory at
`cache/browser-probe`. Code that lists or sizes the cache must treat each
entry as a file or a directory, and use the `std::error_code` overloads; the
throwing `fs::file_size` on that directory aborted `pulp cache status` with
"Is a directory" on any host that had run a browser-capture test first.
`cli-cache-status-subdir` seeds an isolated `PULP_HOME` with a nested
directory. The Rust `pulp cache status` lists regular files only, so it omits
such a directory rather than failing.

## Configure defaults carry `-DPULP_DEV_BUILD=ON`

`configure_default_args` (`tools/cli/configure_defaults.hpp`, mirrored in
`experimental/pulp-rs/src/cmd/orchestrate.rs`) adds `-DPULP_DEV_BUILD=ON` on
a fresh configure or when the cache never recorded the option, and keeps a
recorded value; `create_standalone_configure_command` passes it outright.
That is what records the on-disk `ui.js` hot-reload path in a developer
build. `pulp ship sign|package|release` on a dev build dir configure and build
`build-ship/` with the option off and ship from there
(`ship_dev_build_guard.hpp`; `--allow-dev-build` ships `build/` as it is).
Keep the two `configure_default_args` and their tests
(`test/test_cli_configure_defaults.cpp`, the Rust unit + parity tests) in
step when changing either.

## CLI Git/CMake shell helpers

`tools/cli/cmd_project_common.cpp` and `tools/cli/cmd_misc.cpp` shell out to
`git` / `cmake` from unit-tested helper paths, including Windows CI. Keep
output redirection platform-aware: POSIX uses `/dev/null`, but Windows
`cmd.exe` needs `NUL`. Do not add raw `2>/dev/null` or `>/dev/null 2>&1` in
these files; route new call sites through the shared `stderr_to_null()` or
`output_to_null()` helpers in `tools/cli/shell_redirect.*` instead. Otherwise
Windows can leak "The system cannot find the path specified." into stderr,
misreport clean/dirty git state, or fail origin-main probes even though the
same tests pass on macOS/Linux. The `pulp status quotes source checkout paths
before reading Git metadata` test covers the stderr contract locally; Windows
CI is the platform proof for the null-device behavior.

### pin / unpin / floating SDK mode

`pin` is the primary command name; `bump` survives as a deprecated alias
through `cmd_project`'s dispatch (`if (sub == "pin" || sub == "bump")`).
When adding a new project subcommand, add the canonical name AND keep
any old alias for one minor release — existing scripts and skill examples
break otherwise.

The Rust user-facing CLI must mirror the same surface in
`experimental/pulp-rs/src/cmd/project.rs`, `experimental/pulp-rs/src/main.rs`,
and `experimental/pulp-rs/src/help.rs`. Do not update only the C++ command:
`pin`, `bump`, `unpin`, and `undo` all need Rust parser/help coverage too.

`pulp project unpin` rewrites `pulp.toml`'s `sdk_version` to `"latest"`
in-place (single-line value swap, preserving surrounding TOML
structure and comments). Do NOT delete the field — downstream tooling
that greps for it loses a clear signal. The dispatch entry lives at
the same spot as `pin`/`bump`/`undo` and shares `find_bumpable_project_root_from`.

`sdk_version = "latest"` is the floating-SDK marker. Resolution happens
in `read_sdk_version()` (cli_common.cpp) — `"latest"` becomes the
newest installed version under `~/.pulp/sdk/<x.y.z>/`, falling back to
`PULP_SDK_VERSION` when none are installed. Callers that need to
distinguish the floating marker from a real semver use
`read_raw_sdk_version()` + `is_floating_sdk()`. Don't open-code the
"latest" comparison anywhere — both helpers are exported from
cli_common.hpp so the comparison stays in one place.

`pulp create` writes `sdk_version = "latest"` by default
(cmd_create.cpp). The `--pin` flag opts into exact-version pinning
at create time. Both code paths print a discoverable post-create
message about `pulp project pin` so users learn the opt-in command
without hunting.

The Rust-native `pulp create --ci` path is a scaffold-only fallback: it
parses the full create flag inventory for help/parity, but full-path flags
such as `--pin` and `--debug` only take effect through the delegated C++
create path. Keep those flags modeled in `CreateArgs` so the native `--ci`
path can warn when it ignores them instead of silently treating them like
typos.

## `pulp pr` — shim over `shipyard pr`

By default `pulp pr` delegates to `shipyard pr` (on PATH), forwarding argv.
Shipyard owns skill-sync, version-bump, PR creation, tracking state, and
cross-host validation; `pulp pr` exists so the old invocation, the `/pr`
slash command, and natural-language triggers in the `ci` skill all continue
to work. Users can explicitly opt out per checkout with
`pulp config set pr.workflow github` or `manual`, or for one command with
`--workflow` / `PULP_PR_WORKFLOW`.

Invariants:

- When `shipyard` is on PATH, `pulp pr` execs `shipyard pr <args>` and exits
  with shipyard's status. Do NOT add pre/post-processing in `cmd_pr.cpp` —
  shipyard is the single source of truth.
- When `shipyard` is NOT on PATH, `pulp pr` prints an install hint pointing
  at `tools/install-shipyard.sh` and exits non-zero. It must NOT silently
  fall back to `gh`; that is how Shipyard tracking gaps happen. Update the
  hint text in `cmd_pr.cpp::print_install_shipyard_hint()` when the install
  path changes.
- `pr.workflow=github` is the explicit GitHub CLI path. It requires `gh` on
  PATH, runs the native gate/bump/PR flow, and leaves Shipyard tracking
  disabled by design.
- `pr.workflow=manual` prints the suggested commands and exits before
  pushing or creating a PR.
- `pulp status` reports the effective PR workflow and selected tool health.
- `--native` keeps the legacy in-process orchestrator for forensic/debugging
  use. Do not use it as the default path and do not document it as the
  primary surface — Shipyard-managed `shipyard pr` is the primary surface.
- `pulp pr` (shim or `--native`) still refuses to run on `main`.

Gotchas:

- **Changing `cmd_pr.cpp` triggers the cli-maintenance skill-sync gate.**
  If you're modifying the shim, the install hint, or `--native` logic,
  add a bullet here and you're covered. If the change is mechanical (e.g.
  renaming a helper) and genuinely doesn't need skill documentation, add a
  `Skill-Update: skip skill=cli-maintenance reason="..."` trailer on the
  tip commit.
- **Don't call the Python scripts (`skill_sync_check.py`,
  `version_bump_check.py`) by hand.** `shipyard pr` calls them with the
  right flags via the shim. Direct invocation skips the commit-trailer
  parsing and the PR-body rendering.
- **Bump level is per-surface.** A plugin-only `feat:` in a commit subject
  does not upgrade the SDK. The `Version-Bump: <surface>=<level>` trailer
  is authoritative and surface-scoped.
- **`pulp version check --with-bump-check`** is the fast sanity check to
  run *before* `pulp pr` if you want to see what the gate will say. Same
  script, `--mode=report`.

## `pulp macos` — per-PR macOS-runner retargeting

`tools/cli/cmd_macos.cpp` plus `.github/workflows/build-macos.yml`.

`pulp macos retarget --pr N --to <local|namespace|github-hosted>` cancels
any in-flight macOS-bearing workflow_runs for PR N (from both `build.yml`'s
matrix and any prior `build-macos.yml` dispatch) and fires a fresh
`gh workflow run build-macos.yml --ref main --field pr_number=N --field
target_ref=<pr-head> --field runner=<choice>`. The workflow definition must
come from protected `main`: running PR-authored workflow control on a manual
dispatch can poison persistent CI state before the exact PR checks execute.
The trusted workflow validates the open internal PR's repository, base, ref,
and immutable SHAs before fetching and detaching to its head. The build job has
no cache writer or elevated token and uses only run-unique writable paths;
checks-write-only controller jobs create one pending exact-head check before
execution and complete it afterward, without checking out or executing PR code,
after revalidating the complete base/head
repository, ref, and SHA identity. The local route always fails closed until a
separately proven two-account Tart class prevents PR code from reaching the
guest's Actions runner account. Namespace accepts only its exact approved profile.
Inside the build job, every PR-controlled command runs as the separate `nobody`
uid under an empty allowlisted environment, so protected-main Actions runtime
cache credentials and command-file paths never reach PR code.

Why a separate workflow file (and not just a new `pulp pr --retarget-macos`
flag): the `build.yml` matrix couples Linux/Windows/macOS into one
workflow_run. Rerunning macOS via that matrix re-runs Linux/Windows too.
`build-macos.yml` is independent — its trusted reporter produces a
`macos`-named check on the resolved exact PR head that supersedes the matrix's
same-named check by recency. Branch protection's required-check name stays one
stable token.

`pulp macos status --pr N` reads the latest `macos` check from the GitHub
check-runs API for the PR's head SHA. Useful for confirming a retarget
landed and which runner pool picked it up.

Repo variables the workflow reads (defined globally for `build.yml`'s
overflow logic; reused here unchanged):
- `PULP_LOCAL_MACOS_RUNS_ON_JSON` — `--to local`
- `PULP_NAMESPACE_BUILD_MACOS_RUNS_ON_JSON` — `--to namespace`
- (`--to github-hosted` is always `"macos-15"`, no var needed)

When this is the right tool vs. `shipyard rescue`:

| Goal | Tool |
|------|------|
| Move one PR's macOS to a different pool without disturbing Linux/Windows | `pulp macos retarget` |
| Move multiple PRs' workflow_runs to a different provider (cancel + redispatch the WHOLE workflow) | `shipyard rescue` |

## `pulp overflow` — macOS overflow routing

`tools/cli/cmd_overflow.cpp`. Wraps three repo variables that
`.github/workflows/build.yml`'s resolve-provider reads:

| Var | Purpose |
|-----|---------|
| `PULP_LOCAL_MACOS_RUNS_ON_JSON` | Selector when local has capacity |
| `PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON` | Generic selector when local is saturated; bare `local-only` disables overflow |
| `PULP_LOCAL_MAC_OVERFLOW_THRESHOLD` | BUSY count that trips overflow |

Surfaces:

- `pulp overflow status` — show current state, including which runner
  the local target points at, the overflow target, threshold value, and
  registered self-hosted runners (if the default token can list them).
- `pulp overflow enable [--to <selector>]` — set the overflow target.
  Default `--to "macos-15"` for free GH-hosted; pass
  `--to '"namespace-profile-generouscorp-macos"'` for paid Namespace.
- `pulp overflow disable` — write the bare `local-only` sentinel. Note this
  only changes future dispatches; in-flight cloud runs keep running.
- `pulp overflow threshold [N]` — get (no arg) or set the BUSY count.

Unset and empty overflow values restore `build.yml`'s GitHub-hosted
`macos-15` default; they do not disable overflow. Namespace-specific selectors
remain separate break-glass variables for explicit operator routing.

## `pulp upgrade --check-only`

Route native checks before the update hook. A current `pulp-cpp` reads only
local data even with `--json` alone. Keep the launcher’s `.pulp-upgrade.lock`
name in install help. The engine must never probe nearby tools. Quote its
own install directory in repair instructions. Test both binaries and forced
rollback in `test/test_audio_release_pair.py`.

The sandbox E2E harness runs this command with
`PULP_UPDATE_CHECK_DISABLED=1` and expects a non-silent, network-free result.
If the update cache is empty in that mode, print the installed CLI version
and an explicit disabled/not-queried latest-version line instead of probing
GitHub Releases. Otherwise PR sandbox lanes can fail spuriously when GitHub
release fetches are blocked or rate-limited.

The CLI build guard uses the higher of `sdk_version` and `cli_min_version`.
Accept plain versions and a single `v` or `V`. Print bare versions in
commands and use one `v` in release URLs. Exercise both guards and the
native shell-out tests with temporary homes.

## Installer paths

Check `install.sh` with a complete second set of tools earlier on PATH.
Record launches and confirm the other tools stay idle. Check the printed
path with a space and an apostrophe, then repeat the install. A quoted
directory ending in a space and `#1` is a different PATH entry.

Keep profile edits in the installers. The engine has no install path.
A direct `pulp-cpp upgrade --install` must leave the CLI, SDK, PATH,
MCP selection, cache, pending marker and backups untouched. Test both
a paired engine and one renamed to `pulp` in an isolated directory.

## `pulp run --headless / screenshot / live audio flags`

`tools/cli/cmd_run.cpp` plus the shared parser in
`tools/cli/cmd_run_parse.cpp` (`parse_run_options` / `assemble_launch_args`)
expose CI-friendly rendering flags and live-audio inspection flags on top of
the basic launch path. The Rust front end mirrors this surface in
`experimental/pulp-rs/src/cmd/run_parse.rs`; keep both parsers and forwarding
orders in lockstep.

- `--headless` — run the standalone offscreen (no window). Forwarded
  as `--headless` and as the `PULP_HEADLESS=1` env var so binaries
  that read either source pick it up.
- `--screenshot <path>` — save a PNG to `<path>` after rendering.
  Implies `--headless`. Forwarded as `--screenshot <path>` AND
  `PULP_SCREENSHOT=<path>`. If `--headless` is set without an
  explicit screenshot path, the CLI writes
  `build/<target>.png` so simple invocations still produce an
  artifact.
- `--frames <n>` — number of frames to render before capturing
  (default 1). Forwarded as `--frames <n>` AND `PULP_FRAMES=<n>`.
- `--watch` — re-launch the binary on file changes via the existing
  `watch_loop` plumbing. Composes with the headless flags so dev
  loops can render PNGs on every save.
- `--audio-inspector` — open the live Audio Inspector. Forwarded as
  `--audio-inspector` and `PULP_AUDIO_INSPECTOR=1`.
- `--audio-probe-json <path>` — write live probe metrics JSON and exit.
  Implies `--headless`, but does not imply a screenshot artifact. Forwarded
  as `--audio-probe-json <path>` and `PULP_AUDIO_PROBE_JSON=<path>`.
- `--audio-scope-json <path>` — write versioned live Audio Scope JSON and
  exit. It owns the acquisition flags `--audio-scope-window`,
  `--audio-scope-trigger`, and `--audio-scope-channel`; those flags are only
  valid with `--audio-scope-json`. Forward all four argv values plus
  `PULP_AUDIO_SCOPE_JSON`, `PULP_AUDIO_SCOPE_WINDOW`,
  `PULP_AUDIO_SCOPE_TRIGGER`, and `PULP_AUDIO_SCOPE_CHANNEL`.
- `--audio-capture-wav <path>` — write the live output ring to a WAV and
  exit. It owns `--audio-capture-frames`, implies `--headless`, does not
  imply a screenshot artifact, and shares the single live capture FIFO with
  `--audio-inspector` / `--audio-scope-json`. Forward the argv pair plus
  `PULP_AUDIO_CAPTURE_WAV`; forward `PULP_AUDIO_CAPTURE_WAV_FRAMES` only when
  the frames option is explicitly positive. Keep the C++ parser, Rust parser,
  C++ help, Rust help, docs/status entry, and skill text in sync.

The CLI parser is unit-tested in `test/test_cli_run_options.cpp`
(parse + forwarding contract) and end-to-end shell-out coverage lives
in `test/test_cli_shellout.cpp`, which exercises
the discover-binary → launch-with-flags → PNG-on-disk path against the
fixture binary in `test/fixtures/cli_run_fixture.cpp`. Rust parser and
orchestrator parity lives in `experimental/pulp-rs/src/cmd/run_parse.rs`
and `experimental/pulp-rs/src/cmd/orchestrate.rs` tests; update these in the
same PR whenever the C++ run parser gains a user-facing flag.

Gotchas:

- The legacy `--inspect`, `--inspect-capability`, and
  `--inspect-runtime-eval` launcher flags are retired. Both C++ and Rust parsers
  reject them with `pulp control` guidance; do not advertise or forward them.
- `--screenshot` without a path argument exits 2 with a diagnostic.
  Bad `--frames` (non-integer / <= 0) exits 2 too. Both are caught
  before project resolution so they fail fast in `--help`-adjacent
  contexts.
- CLI-owned launcher flags must appear before `--`; tokens after `--`
  are passed through to the launched binary. Do not document
  `pulp run -- --screenshot ...` as the screenshot path — use
  `pulp run --headless --screenshot ...` and reserve `-- ...` for
  target-specific arguments.
- Both argv AND env vars are set on every invocation. Do not remove
  the env-var fallback — older standalone binaries (and the
  `pulp-screenshot` flow) read env first.
- `--watch` is consumed by the CLI; it is NOT forwarded to the
  launched binary. The launched binary just sees the headless
  flags.
- `--audio-scope-json` cannot be combined with `--audio-inspector` because
  both consume the live capture FIFO.

## `pulp licenses`: a built bundle's third-party notices

`tools/cli/cmd_licenses.cpp` reads the `ThirdPartyNotices.json` that
`pulp_add_plugin` writes into each bundle, through the same parser the
runtime `pulp::format::third_party_notices()` uses, so the CLI and an About
view can never disagree. `--check` exits non-zero when
`sdks_without_manifest` is non-empty (older bundles that still carry `unattributed_targets` also fail): a notice list
with a gap must fail loudly, never print as complete. It takes a file path,
so it is CLI-only in the MCP parity baseline.

## `pulp validate` — plugin-format validators

Runs `clap-validator` / `pluginval` / `auval` / optional AAX validator
on built plugins in `build/{CLAP,VST3,AU,AAX}`. Lives in
`tools/cli/cmd_validate.cpp`.

Modes:

- Default — best-effort. Missing validators skip gracefully but emit a
  loud WARNING at the end listing each missing tool + install hint.
- `--strict` — CI enforced tier. Any "skipped because tool not
  installed" upgrades to exit 1. Use in CI gates.
- `--all` — also run optional `vstvalidator` + full AAX validation.
- `--json` / `--report <path>` — emit structured report
  (`validation-report-v1.schema.json`).
- `--screenshot` — capture plugin editor PNGs under
  `artifacts/screenshots/` through `pulp::view::capture_view()`.
- `--target {standalone|auv3|macho|all} <bundle...>` — run macOS runtime
  validators on explicit bundle paths instead of walking `build/`.

Gotchas:

- **Missing-tool skip is NOT a silent pass.** The advisory at the end
  of the run enumerates absent tools; `--strict` gates CI on it. A
  green run without all four validators is *not* the same as a run
  where all four passed — the advisory makes that visible.
- **Each missing tool is reported once** even across many plugins.
  The `note_missing` helper de-duplicates by tool name.
- **Install hints are embedded in the code** — if you add a new
  format lane, wire `note_missing("<tool>", "<format>", "<hint>")`
  alongside the `++skipped_missing_tool` bump in the skip branch.
  Otherwise `--strict` won't know about it.
- **Exit code still follows `failed > 0` first.** `--strict` only
  adds "OR any skipped-missing-tool" on top. Genuine validator
  failures still fail without `--strict`.
- **Validator-discovery preflight.** Before launching any
  validator binary, `pulp validate` runs the same discovery used by
  `pulp doctor --validators` and aborts cleanly if any candidate has
  a broken code signature (the "ripped from .app bundle" pattern,
  where amfid SIGKILLs the binary at launch with exit 137 / zero
  stderr). If you add a new validator to `cmd_validate.cpp`, also
  add it to the priority list in `tools/cli/validator_discovery.cpp`
  so the preflight covers it.
- **Keep `/validate` and the plugin guide current.** The slash command and
  `docs/guides/claude-code-plugin.md` command table must describe the same
  validator set and options as `cmd_validate.cpp`,
  `docs/reference/cli.md#validate`, and `docs/status/cli-commands.yaml`.
  Do not describe `pulp validate` as only `auval` / `clap-validator` /
  `pluginval`; AAX, optional `vstvalidator`, reports, screenshots, strict
  mode, and `--target` are part of the current surface.
- **MCP mirrors project screenshot capture through `pulp_validate`.**
  `pulp_validate` accepts `screenshot=true` and forwards `--screenshot` to
  `cmd_validate.cpp`. Keep `tools/mcp/mcp_tools.cpp`, `tools/mcp/pulp_mcp.cpp`,
  `test/test_mcp_server.cpp`, `docs/guides/claude-code-plugin.md`, and the
  `pulp_screenshot` wording aligned so agents do not treat the demo/script
  fixture renderer as the project plugin capture API.

### `pulp doctor --validators`

Discovers `auval` / `pluginval` / `clap-validator` across well-known
paths (system → cask app bundle → PATH → `~/.cargo/bin`) and verifies
each candidate's code signature is intact. The pure-logic core lives
in `tools/cli/validator_discovery.{hpp,cpp}` (no `cli_common` link
deps — same isolation pattern as `version_diag` / `projects_registry`),
so unit tests in `test/test_cli_validator_discovery.cpp` can stub
`path_exists` / `path_owner_uid` / `assess_signature` without shelling
out to `spctl`.

Signature assessment runs `codesign --verify` first (authoritative
integrity check) and only treats specific verdicts as Broken:

- "invalid resource directory" / "directory or signature have been modified"
- "invalid Info.plist" / "plist or signature have been modified"
- "a sealed resource is missing or invalid"
- "main executable failed strict validation"

Anything else — including unsigned `cargo` binaries and system CLI
tools that `spctl` rejects with "code is valid but does not seem to
be an app" — is treated as Healthy because amfid won't kill them at
launch. The naive `spctl --assess` check the issue spec proposed
catches the failure mode but ALSO false-positives on `auval` and
cargo-installed `clap-validator`; the layered check fixes that.

`--fix` removes broken **user-owned** copies (uid matches `getuid()`).
Broken **root-owned** copies print `sudo rm <path>` and never
auto-elevate — that's the safety boundary the spec is explicit about.

When adding a new validator: extend the `kValidators` array in
`validator_discovery.cpp`, add its priority paths to
`validator_priority_paths()`, and add a unit-test scenario covering
all four states (Healthy, user-owned Broken, root-owned Broken,
Missing).

### `pulp doctor --host-quirks` (host-quirks integration plan P2)

Reports the runtime DAW host-quirks policy. `cmd_doctor.cpp` reads the
`pulp::format` host-quirks API directly:

- `resolve_quirk_policy()` → effective `QuirkFilter` + `QuirkPolicySource`
  (compile default / `PULP_HOST_QUIRKS` env / `set_host_quirk_policy()` API)
- `detect_host_info()` → detected DAW + version
- `resolved_quirks(type, version)` + `enumerate_quirk_fields(...)` → the
  per-flag table (name · tier · enforced)

`--host-quirks` (and the `pulp doctor quirks` synonym) prints **only** the
section and exits 0 — that's the scriptable surface the `cli-doctor-host-quirks*`
ctest cases pin. The same section is also appended to the default
`pulp doctor` human output (gated on `mode.empty() && !ci_mode`).

Gotchas:
- The override-hint line always literally contains `off|validated-only|all`,
  so a ctest `PASS_REGULAR_EXPRESSION` for a specific policy must anchor on
  the **source label** (`... (PULP_HOST_QUIRKS env)`), which appears only on
  the policy line — not on the hint line. See the three `cli-doctor-host-quirks*`
  tests in `tools/cli/CMakeLists.txt`.
- `PULP_HOST_QUIRKS` is parsed **once per process** (cached), so each policy
  variant needs its own `add_test` (fresh process), not a single invocation.
- The policy is layered on the compile-time `PULP_HOST_QUIRKS_DEFAULT_POLICY`;
  with nothing set the source reads "compile default" and behaviour is
  unchanged. Full precedence + the override API live in
  `docs/reference/host-quirks-policy.md`.

### `pulp doctor --au-cache`

`cmd_doctor.cpp` accepts `--au-cache` to refresh macOS AU registration metadata
by stopping `AudioComponentRegistrar`; `--dry-run` prints the command instead.
The flag is accepted on every platform and is a no-op with exit 0 outside
macOS so cross-platform scripts do not need OS conditionals. Keep this flag in
`docs/reference/cli.md#doctor`, `docs/status/cli-commands.yaml`, and
`.claude/commands/doctor.md` whenever the behavior changes.

## `pulp upgrade` — self-update

The shipped Rust launcher checks for updates by default. Parse `upgrade` in
Rust even with repeated `--no-color`. Reject positional versions and an empty
`--to` with exit 2. Keep `upgrade` in Rust even with `PULP_USE_CPP`. A legacy
engine can treat a query as an install. Preserve the original arguments for
other commands under rollback. Test upgrade routing with a private
`PULP_HOME`, a delegate that records its arguments and
`PULP_UPDATE_CHECK_DISABLED=1` to prevent installation. For the Cargo
build guard, use a copied launcher inside a literal `target` directory,
an explicit `--to X.Y.Z` and an empty local `PULP_UPGRADE_INSTALL_TARBALL_DIR`.

For release checks, put the candidate tools in that private archive
directory and unset `PULP_UPDATE_CHECK_DISABLED` on the isolated child.
Resolve the launcher before discovery. Verify the incoming release,
reserve the directory, then publish all payloads. Retain that reservation
through the optional broker transaction. Keep the parent input readable
to test that probes receive no input.

The release workflow (`.github/workflows/release-cli.yml`) defines asset
names. Keep `tools/cli/upgrade_url.hpp` and `test/test_cli_upgrade_url.cpp`
aligned with the published assets.

Convention (don't drift):

```
Asset = "pulp-<platform>-<arch>.<ext>"  (NO version in the filename)
URL   = ".../releases/download/v<version>/<asset>"
arch  = "arm64" | "x64"                  (NOT "x86_64")
ext   = "zip" for windows, "tar.gz" otherwise
```

Gotchas:

- **Don't bake the version into the asset filename.** The version sits in
  the release *tag* (path segment `v<version>`), not in the file name.
  `test_cli_upgrade_url.cpp` explicitly fails if the version reappears
  in the filename because that shape makes every upgrade URL miss the
  uploaded asset.
- **Use `x64`, not `x86_64`.** The release workflow uploads under `x64`.
- Keep the launcher, engine and MCP server together when upgrading.
- **If you change `upgrade_url.hpp`, update the regression test in the
  same PR.** Both live at HEAD; drift between them is the whole reason
  the header exists.

## Release floors reach C++ through a generated header

`tools/scripts/release_product_matrix.json` is the single home of release
floors such as `checksum_manifest_floor`. The SDK installer in `cli_sdk.cpp`
uses the generated value. `tools/cmake/PulpReleaseMatrix.cmake`
reads it and `release_floors_gen.h.in` is configured into
`${CMAKE_BINARY_DIR}/tools/cli/release_floors_gen.h`, next to
`pulp_version_gen.h`. Any target that compiles one of those sources outside
`pulp-cli` must configure that header too; `cli_tests.cmake` does it for
`pulp-test-cli-support-objects`, which compiles `cli_sdk.cpp`. The
`SingleOwnerReleasePublication` tests in
`test_release_workflow_test_step.py` fail if a CLI source carries its own
copy of the floor literal.

## `pulp version --json`

The Rust user-facing `pulp` binary supports `pulp version --json` for a
machine-readable version snapshot (`cli`, `plugin`, `plugin_min_cli`,
`plugin_json_path`) using the same semver-compatible field shape as
`pulp doctor --versions --json`. `pulp-cpp version` remains the
rollback/delegate command and does not own this JSON lane. Keep
`docs/reference/cli.md`, `docs/status/cli-commands.yaml`,
`experimental/pulp-rs/src/cmd/version.rs`, `version_info.rs`, and
`experimental/pulp-rs/tests/version_parity_test.rs` aligned when this
surface changes.

## `pulp version check`

Validates consistency across the version-bearing surfaces:

- SDK: `CMakeLists.txt` `project(... VERSION x.y.z ...)` ↔ compile-time `PULP_SDK_VERSION` constant.
- AU metadata: the AU Info.plist template must use the computed integer form instead of a hardcoded version.
- Changelog: the latest `CHANGELOG.md` heading must match the framework version.
- Claude plugin: top-level `"version"` in `.claude-plugin/plugin.json` (semver).
- Marketplace: top-level `"version"` in `.claude-plugin/marketplace.json` (must match `plugin.json`).
- Marketplace entry: `.claude-plugin/marketplace.json` `plugins[0].version` (must match `plugin.json`).
- Optional bump gate: `--with-bump-check` also runs `tools/scripts/version_bump_check.py --mode=report`.

Gotcha: JSON files can have multiple `"version"` fields (for example, top-level `version`, `metadata.version`, and `plugins[0].version`). The check uses the in-repo JSON parser so top-level and marketplace-entry versions stay distinct; do not replace that with ad hoc regex extraction.


### Note: pulp scan / pulp host added

These commands live in `tools/cli/cmd_host.cpp` (scan + host share a
file). When changing scanner.scan() signatures, update cmd_host.cpp's
ScanOptions construction in lockstep — the cross-format loop builds an
options struct per iteration.

#### `pulp scan --no-load`

Filesystem-only enumeration mode. Installed Rust `pulp scan` is
already filesystem-only and filename-derived; it accepts `--no-load`
for C++ surface parity. The sibling `pulp-cpp scan` rich path opens
bundles where needed to read entry-point metadata, so `pulp-cpp scan
--no-load` is the safe escape hatch when a malformed plug-in crashes
the scanner. `pulp scan --help` is handled by the Rust CLI help path;
`pulp-cpp scan --help` likewise returns before rich scanning so users
can discover the flag while diagnosing a broken plug-in.

#### Cross-binary `pulp project bump` ↔ `undo` parity

C++ and Rust both serialize `bump-undo-*.json` records but with
slightly different field sets — Rust writes a transient `notes:[...]`
array that the C++ writer never emits. The C++ JSON parser was
desync-prone on unknown ARRAY/OBJECT values; hardened in commit
`8f29b1fd` to skip them cleanly. When extending the undo schema,
keep both writers + the C++ parser in lockstep, and add a fixture-
level test in `test/test_cli_project_bump.cpp` that round-trips both
directions.

#### `pulp projects list --json`

The Rust binary always had a `--json` lane; the C++ port for parity
landed via `70e94dd7`. `pulp projects` is the only `projects`
subcommand with `--json` today — `add`/`remove` are write-only and
report success via exit code.

### `pulp coverage diff` — local diff-coverage gate

`pulp coverage diff` (in `tools/cli/cmd_coverage.cpp`) is a thin
shell-out to `tools/scripts/local_diff_cover.sh`. The script is the
single implementation; the CLI subcommand, the
`.claude/commands/coverage-diff.md` slash command, and the pre-push
hook all delegate there. Threshold + filters live in
`tools/scripts/coverage_config.json` — that JSON is the single source
of truth; `.github/workflows/coverage.yml` reads it via `jq` so the
CI gate stays in lockstep. When changing the threshold, edit the JSON
once and don't touch any of the four invocation surfaces. Anti-drift
test: `tools/scripts/test_local_diff_cover.py::WorkflowSourceOfTruthTests`
fails if a future edit hardcodes `--fail-under=NN` back into the
workflow.

### `pulp minos` — minimum-OS tooling

`pulp minos` (in `tools/cli/cmd_minos.cpp`) is a thin shell-out, same
shape as `pulp coverage`. Two subcommands, two scripts:

- `pulp minos measure <binary>` → `tools/scripts/measure_min_os.py --measure`.
  Reports one binary's OS floor by format (`macho`/`elf`/`pe`) read from the
  artifact itself.
- `pulp minos sweep [args...]` → `tools/scripts/sdk_consumer_sweep.py`. Rebuilds
  every downstream consumer against one installed SDK and compares each floor to
  the SDK floor. All args pass through (`--sdk-prefix`, `--only`, `--dry-run`,
  `--json`).
- `pulp minos update [args...]` / `pulp minos publish-runbook [args...]` →
  `tools/scripts/sdk_consumer_update.py` (the subcommand name is prepended, then
  args pass through). `update` bumps every consumer's SDK pin (dry-run default;
  `--open-prs` to open PRs); `publish-runbook` prints the republish steps
  (prints only — never builds/signs/publishes). Pin-detect/rewrite + runbook are
  pure and unit-tested in `test_sdk_consumer_update.py`; the clone/PR side
  effects are gated and integration-light.

Surfaces that must stay in lockstep (the scripts are the single
implementation; everything else delegates):

- CLI subcommand `tools/cli/cmd_minos.cpp` + table entry in `pulp_cli.cpp` +
  decl in `cli_common.hpp` + `cmd_minos.cpp` in `tools/cli/CMakeLists.txt`.
- Slash command `.claude/commands/minos.md`.
- MCP tool `pulp_minos` in `tools/mcp/pulp_mcp.cpp` (tools_list_json entry +
  dispatch arm) with `handle_minos` in `tools/mcp/mcp_tools.{hpp,cpp}`. It
  exposes only `measure` (RPC-shaped); the `sweep` is CLI-only because it clones
  and builds many repos — say so in the tool description, don't add a sweep arg.
- Manifest `docs/status/cli-commands.yaml` + reference `docs/reference/cli.md#minos`.
- User guide `docs/guides/minimum-os-support.md` (plain-language explainer).

The SDK's own floor is data in `tools/deps/min_os.json`, pinned into every build
by `tools/cmake/PulpMinOs.cmake`; the sweep registry is
`planning/sdk-consumers/consumers.yaml` with public build knobs in
`tools/scripts/sdk_consumer_sweep_recipes.yaml`. Shell-out coverage:
`cli-minos-*` ctest cases in `tools/cli/CMakeLists.txt`.

## Phase 0 host-contracts touchpoints

`tools/cli/cmd_host.cpp` calls `PluginSlot::process()` which now takes
a `ParameterEventQueue`. When adding new CLI hosting commands, include
`pulp/host/parameter_event_queue.hpp` and pass an empty queue if you
have no automation to deliver. See `docs/reference/host-thread-rules.md`
for the full contract.

## `pulp projects` + registry wiring

`pulp projects list/add/remove` live in `tools/cli/cmd_projects.cpp`.
The JSON file at `~/.pulp/projects.json` (or `$PULP_HOME/projects.json`)
is maintained by `tools/cli/projects_registry.{hpp,cpp}` and is
populated automatically from `cmd_create.cpp` on successful scaffold
via `pulp::cli::projects_registry::add_project(...)`.

Design decision: **registry is authoritative.**
`pulp create` writes to it; `pulp projects add/remove` is the user
surface; `pulp doctor --versions --scan-parents` walks CWD ancestors
as an opt-in diagnostic but never mutates the registry. No silent
disk scans.

Gotchas:

- **`projects_registry` is deliberately decoupled from `cli_common`.**
  Same rule as `version_diag` — the unit test (`pulp-test-cli-
  projects-registry`) links just `projects_registry.cpp` +
  Catch2 so the test binary stays small. Don't reach into
  `cli_common.hpp` from inside the registry module.
- **`add_project` dedupes by canonical path, not by string.** The
  canonicalish helper resolves symlinks via
  `fs::weakly_canonical`; `/tmp/...` and `/private/tmp/...` land at
  the same canonical form on macOS. Registry round-trip tests must
  canonicalise the `TempDir.path` up front or `REQUIRE(x == y)`
  comparisons will break.
- **Missing-on-disk entries are kept, not pruned.** Stale-entry
  policy (from the design doc): the entry is flagged with a
  `(missing)` line and a copy-paste `pulp projects remove <path>`
  hint — never auto-removed. Only explicit `pulp projects remove`
  (or a manual JSON edit) mutates the registry.
- **Nested parent + child both appear under `--scan-parents`.** The
  scan returns deepest-first. The caller (`cmd_doctor`) dedupes
  against the active project but keeps both ancestors if both
  contain a `pulp_add_*` macro. The user resolves the ambiguity —
  we surface both rather than picking arbitrarily.
- **`--scan-parents` reads `CMakeLists.txt` with a simple regex**
  (`\bpulp_add_[A-Za-z0-9_]+\s*\(`). Matches any `pulp_add_*` macro
  the SDK introduces without requiring a new entry here.

## `pulp project pin` / `pulp project bump` / `pulp project unpin` / `pulp project undo`

`pulp project pin` (plus deprecated alias `bump`), `pulp project unpin`,
and `pulp project undo` live in
`tools/cli/cmd_project.cpp` and delegate to the pure-logic core in
`tools/cli/project_bump.{hpp,cpp}`. Behavior summary:

- In standalone SDK-mode projects (`pulp.toml` without Pulp's `core/`
  source tree), bump treats `pulp.toml` `sdk_version` as the SDK pin,
  rewrites it together with the versioned `find_package(Pulp X.Y.Z ...)`
  call, and leaves `project(NAME VERSION ...)` alone as the app/plugin
  product version.
- In legacy source-embedded projects, bump reads `CMakeLists.txt`,
  locates the first Pulp pin (FetchContent GIT_TAG,
  `pulp_add_project(VERSION ...)`, or `project(NAME VERSION ...)`),
  rewrites it atomically, records an undo batch, and prints migration
  notes for the hop.
- `--all` iterates `~/.pulp/projects.json`.
- `unpin` rewrites standalone `pulp.toml` `sdk_version` to `"latest"`
  without deleting the field; that is the floating-SDK marker.
- Undo reads `bump-undo-<timestamp>.json` and reverts each bumped
  entry's recorded edits. New undo files may contain multiple edits
  across `pulp.toml` and `CMakeLists.txt`; legacy one-edit files are
  still parsed.

Gotchas:

- **Singular `project` command, not `projects`.** Registry commands
  (`pulp projects list/add/remove`) are plural; per-project pin
  management is singular. Both exist side-by-side in the dispatch
  table — keep them separate in help text and docs.
- **Undo filenames replace `:` with `-`.** ISO-8601 stamps contain
  colons which are illegal on Windows. `undo_batch_path()` maps
  `2026-04-21T14:30:00Z` → `bump-undo-2026-04-21T14-30-00Z.json`.
  Tests pin this; don't "fix" it on POSIX without updating Windows.
- **Dynamic pins (branches, SHAs) are skipped, not failed.**
  `refuse_dynamic_pin()` returns true for anything that isn't
  semver-after-optional-`v`. Status ends up as `"skipped"` with a
  human-readable reason in `failure_reason`. Do not rewrite these.
- **Do not pin the Pulp source checkout with this command.**
  `pulp project pin` is for consumer projects. From the Pulp source
  tree, use `pulp version bump` and the normal release/PR workflow.
- **Standalone mode's source of truth is `pulp.toml` `sdk_version`.**
  If a standalone project has `project(NAME VERSION ...)`, that is the
  app/plugin version and must not be interpreted as the SDK version.
  Keep `pulp.toml` and `find_package(Pulp X.Y.Z ...)` in lockstep.
- **`sdk_path` is rewritten only when it points at a managed Pulp cache.**
  Custom paths are preserved and reported; `pulp build` verifies
  whether they satisfy the requested `sdk_version`.
- **`--allow-cli-skew` is the explicit escape hatch.** By default,
  target SDK versions newer than the installed CLI fail fast and tell
  the user to run `pulp upgrade` first.
- **`--allow-redundant` bypasses the origin/main guard.** `pulp project
  bump` fetches `origin main` best-effort and refuses by default when
  main already pins the target-or-newer SDK. Fetch failures fail open
  so offline users aren't blocked by stale refs. In standalone
  projects, still compare local `pulp.toml` / `find_package(Pulp ...)`
  lockstep before firing the guard: if `sdk_version` already matches
  the target but `find_package` is stale, the command should repair the
  local drift instead of forcing `--allow-redundant`.
- **Managed `sdk_path` rewrites are only real edits when the path
  changes.** If a standalone project already targets the requested SDK
  and `sdk_path` already points at that managed cache, the command must
  return "already at target version" rather than staging a no-op
  rewrite just because the path is managed.
- **`project_bump` is decoupled from `cli_common`.** Same rule as
  `projects_registry` / `update_mode` — the unit test binaries link
  just the module + Catch2. Don't reach into `cli_common.hpp` from
  `project_bump.cpp`.
- **Catch2 test names can't contain `--flag`.** The Catch2 runner
  parses `--foo` as a CLI flag even inside a string argument, so
  ctest's Catch2 invocation fails with "unrecognised token". Rename
  bump-all test cases to "bump all ..." instead of "--all ...".
- **Post-upgrade hook respects `update.bump_projects`.**
  `cmd_upgrade.cpp` reads the key (default `prompt`) and either
  prints the `pulp project pin --all` hint or stays quiet on `off`.
  `auto` is accepted for config compatibility but must not claim
  automatic execution until a new-binary follow-up actually runs the bump.
  If automatic execution is added later, it must run from the
  just-installed binary on a later invocation; the old Windows process
  must not try to spawn `project pin` while `pulp.exe` is still being
  replaced.
- **Git-clean gate uses `git -C <proj> status --porcelain`.** If
  git isn't on PATH, `cmake_is_dirty()` returns false — we refuse
  to block on a missing tool. `--force-dirty` is the explicit
  override for users who WANT to bump alongside other edits.
- **Migration notes print once per bump batch, using the minimum
  old pin as `from`.** That captures the widest set of applicable
  notes when different projects were on different versions.

## `pulp doctor --versions` — version diagnostics

Keep the five version warnings identical in `tools/cli/version_diag.cpp`
and `experimental/pulp-rs/src/diag/findings.rs`. The Rust launcher emits
JSON and delegates the text report to the native CLI. Check the five
`parity_test` fixtures when updating the advice. The report never upgrades
tools. A mismatch alone cannot identify a suitable release. Only suggest
`--install --to X.Y.Z` with the Rust launcher when `--check-only` identifies
a newer version that meets the reported requirements. Compare release order
including development versions in reports. The exemption applies during install.

Gotchas:

- **`version_diag` is deliberately decoupled from `cli_common`.** It
  re-implements its own tiny `read_toml_scalar` / `user_home_dir_local`
  helpers so the unit-test binary can link just `version_diag.cpp` —
  no pulp::runtime link surface. If you add a new helper, keep it
  local unless you've also evaluated the test impact.
- **Always exit 0 even on WARN.** Skew is advisory. Making this
  command gate on skew would break scripts that invoke
  `pulp doctor --versions` as a routine health check in a pipeline.
  This is a design choice, not an oversight.
- **Execution commands can be stricter than `doctor --versions`.**
  `pulp build` / `pulp dev` may reuse the same semver parsing for a
  hard preflight while `doctor --versions` itself remains advisory.
  Keep that split explicit: diagnostics stay 0-exit, execution paths
  decide whether to block.
- **Untagged builds are silently skipped.** Anything that doesn't
  parse as `M.N.P` (e.g. `0.24.0-dev`, a git SHA) has
  `Semver{.comparable = false}`. Skew analysis short-circuits on
  non-comparable inputs per the design doc.
- **Plugin lookup prefers the repo's `.claude-plugin/plugin.json`.**
  The installed-plugin layout inside `~/.claude/plugins/pulp/` or
  `~/.claude-plugin/pulp/` is an open question in the design doc —
  the lookup is best-effort and deliberately forgiving; when in
  doubt it reports "(not found)" instead of failing.
- **`cli_min_version` is optional and additive.** The field only
  becomes meaningful from the first release that needs it; before
  then it's silently absent and skew analysis skips. Don't
  retroactively add it to every `pulp.toml` in the repo.
- **Plugin `min_cli_version` mirrors the same semantics.** A plugin
  `plugin.json` with no `min_cli_version` skips the
  check silently; a newer `min_cli_version` emits the same advisory
  WARN finding in `analyze()` and an inline "needs CLI: >= vX.Y.Z"
  line under the Plugin entry in the human report. The JSON surface
  adds a `plugin_min_cli` top-level field alongside `cli` and
  `plugin` — do not rename it; `tools/scripts/cli_version_check.sh`
  and the `upgrade` skill parse it by key.

The diagnostic also supports `--scan-parents` and `--json` plus the
`~/.pulp/projects.json` registry — see the section above for registry
gotchas. The `--versions` core remains pure-logic and scoped to
`version_diag.{hpp,cpp}`.

Keep follow-up version-diagnostic work independently reviewable: update
checks, migration docs, `/upgrade` skill changes, mode enforcement, and
plugin ↔ CLI skew fields (`min_cli_version`, `plugin_min_cli`, and
`tools/scripts/cli_version_check.sh`) should land as focused issues and
PRs.

### `pulp doctor` — `pulp-mcp` advisory row



`run_doctor_checks()` in `tools/cli/cli_common.cpp` ends with an
**optional** check for the Claude Code plugin's MCP server binary. The
check is purely advisory (never gates the doctor exit code) and resolves
the binary in this order:

1. `pulp-mcp` on `$PATH` (the steady-state after `curl install.sh | sh`).
2. `~/.pulp/bin/pulp-mcp` (the install location, in case `$PATH` didn't
   reload yet in this shell).
3. `<repo_root>/build/tools/mcp/pulp-mcp` (source builds).

When found, the row prints the binary's own `--version` output alongside
`PULP_SDK_VERSION` so users see drift between an old installed
`pulp-mcp` and a newer CLI. **Never escalate this to a hard gate** — the
plugin must remain tolerant of older installed `pulp-mcp` so users on an
older project SDK aren't blocked. Cross-version compatibility belongs in
per-tool feature detection inside `pulp-mcp` itself.

`pulp-mcp` accepts `--version` / `-V` and `--help` / `-h` short-circuit
flags before entering its JSON-RPC stdin loop (`tools/mcp/pulp_mcp.cpp
main()`). Both flags exit cleanly without consuming stdin so the
release-CLI smoke gate and `pulp doctor` can probe the binary without
speaking MCP framing. **Anything new that needs stdin must NOT short-
circuit here** — fall through to the main loop instead.

`serverInfo.version` returned from the MCP `initialize` method is wired
to `PROJECT_VERSION` via `tools/mcp/pulp_mcp_version.h.in`. Hardcoding a
new version string there will be silently overridden by the configure
step; bump the project version instead.

## `pulp doctor --caches` — FetchContent cache health

Like `--versions`, `--caches` is a dedicated diagnostic that
short-circuits the doctor pipeline. It scans Pulp's shared FetchContent
source cache (the one `pulp_register_fetchcontent_source` populates) and
classifies each entry as healthy, dangling-symlink, stale-commit, or
root-owned. Lives in `tools/cli/fetchcontent_cache.{hpp,cpp}` with
`cmd_doctor` and the `cache_preflight_check` helper in
`cli_common.cpp` as the only callers.

Gotchas:

- **Same `cli_common`-decoupling rule as `version_diag`.**
  `fetchcontent_cache.cpp` reimplements `user_home_dir_local` and a
  small env-string helper so the unit-test binary
  (`test/test_cli_fetchcontent_cache.cpp`) can link only
  `fetchcontent_cache.cpp` and Catch2 — no pulp::runtime, no
  cli_common. If you add a helper, keep it local unless you check the
  test impact first.
- **DiscoveryEnv is the unit-test seam.** All filesystem access goes
  through `DiscoveryEnv::lstat` / `stat_follow` / `list_dir` callables
  set up by `make_real_env`. Tests construct their own env with
  deterministic mock callables — they never touch
  `~/Library/Caches/Pulp/`. Adding new classification logic? Put the
  syscalls behind the env so the new behaviour can be covered without
  prepping a fixture cache on the dev's machine.
- **FetchContent scratch dirs (`<dep>-src`/`-build`/`-subbuild`)**
  always coexist with the populated source dir we created. They are
  CMake's own working state, not entries we own. Discovery treats any
  trailing segment of `src`, `build`, or `subbuild` as scratch and
  classifies them Healthy regardless of declared REF — clobbering them
  defeats the configure-time cache. The
  `discover: FetchContent scratch dirs do not register as stale-commit`
  test pins this behaviour.
- **`--fix` only touches user-owned entries.** Root-owned classification
  is the safety gate: an entry whose POSIX uid is not `geteuid()` gets
  `RootOwned` even when the underlying state would otherwise be
  Dangling or StaleCommit, and `apply_fixes` skips it. Agents must
  never silently elevate; the user has to run `sudo rm` themselves.
  On Windows, ownership is treated as user-writable (POSIX uid is a
  no-op concept on the platform that hosts the cache under the user's
  profile by definition).
- **Stale-commit needs both a declared REF AND a cached REF.** When
  `pulp_register_fetchcontent_source` is called without a `REF`
  argument (some optional deps are floated by branch), the entry is
  classified Healthy regardless of directory contents. Adding a new
  cache classification? Mirror this guard so missing-data inputs
  don't fire false positives.
- **Comments in `CMakeLists.txt` are stripped before the regex pass.**
  The `parse_declared_refs_from_text` helper does a line-by-line
  first-`#` cut before scanning. A commented-out
  `pulp_register_fetchcontent_source(foo REF bar)` does NOT pollute
  the declared-refs map, which keeps stale-commit detection honest
  for example/documentation snippets in CMakeLists.
- **Preflight is gated on `needs_configure`.** `pulp build` only runs
  the preflight when CMake will reconfigure; incremental rebuilds
  skip it (the cache scan is cheap but the gate matters more — a
  healthy cache that fits a stale `CMakeCache.txt` would surface the
  bad path eventually but not on the cheap incremental loop).
  `pulp test` mirrors the rule: preflight only runs when a cold-start
  build is needed (no `CMakeCache.txt`).
- **`PULP_SKIP_CACHE_PREFLIGHT=1` bypasses the preflight, NOT the
  doctor command.** Set it in CI environments that intentionally
  curate the cache and would rather see CMake's native error than
  the early gate. `pulp doctor --caches` always runs its scan
  regardless — the diagnostic is the diagnostic.
- **JSON shape is committed.** `pulp doctor --caches --json` prints
  `{"cache_root", "healthy", "entries": [{"name", "path", "status",
  "is_symlink", "resolved_target", "declared_ref", "cached_ref",
  "dep_name", "reason", "remediation", "fixable"}]}`. `status`
  values are `healthy`, `dangling-symlink`, `stale-commit`,
  `root-owned`, `unknown`. Don't rename keys; scripts and the Rust
  CLI port parse them by name.

Adjacent modules to coordinate with: `tools/cmake/PulpFetchContent.cmake`
(the cache-root and sanitize-suffix logic — `default_cache_root` and
`sanitize_ref` in `fetchcontent_cache.cpp` MUST mirror it), and the
build / test commands that call `cache_preflight_check`.

## `pulp config` + update-check

This wires a 24h update-check cache plus a config surface for
`~/.pulp/config.toml`. Key layout:

- **`tools/cli/update_check.{hpp,cpp}`** — pure-logic core. No
  `cli_common` link dep so the unit tests in
  `test/test_cli_update_check.cpp` can compile it standalone (same
  pattern as `version_diag`). Exposes `CacheEntry`, `parse_cache_json`,
  `serialize_cache_json`, `read_cache_file`, `write_cache_file`,
  `is_cache_stale`, `is_newer`, `compose_banner`,
  `write_toml_key_in_section`, and the `Fetcher` interface with a
  real `GitHubReleasesFetcher` (curl/PowerShell) so tests can inject
  a fake and never hit the network.
- **`tools/cli/cmd_upgrade.cpp`** — moved out of `cmd_misc.cpp`. Adds
  `--check-only` reading the cache. Writes
  `banner_shown_for_version` after a successful upgrade so the
  next-invocation banner stays quiet for the version we just installed.
- **`tools/cli/cmd_config.cpp`** — `pulp config get|set|list` with an
  allow-list of keys (`pr.workflow`, `update.mode`,
  `update.check_interval_hours`, `update.channel`,
  `update.bump_projects`, `import_design.default_mode`,
  `import_design.default_emit`, and `claude.send_user_file`).
  Allow-list prevents typos silently inflating the config surface.
- **`tools/cli/pulp_cli.cpp`** — `maybe_emit_update_banner_and_refresh()`
  runs before dispatch. `PULP_UPDATE_CHECK_DISABLED` env short-circuits
  it (used by CI). `banner_blocked_commands` = `config`, `version`,
  `help` so machine-parseable output stays clean.
- **Banner shape** (locked, tested verbatim):
  `Pulp vX.Y.Z available (you have vA.B.C). Run \`pulp upgrade\` or \`pulp config set update.mode manual\` to silence.`
  Emitted on **stderr**, not stdout — never corrupts piped output.

Gotchas:

- **Anonymous GitHub API only.** 60 req/hr/IP. The 24h cache default
  keeps us well under that. Do NOT add authenticated fetches — the
  design is explicit about "no GitHub App, no auth".
- **Background refresh is a detached `std::thread`.** The original
  `std::async` + static-future pattern can block on destructor; the
  current `std::thread(...).detach()` is correct. Do NOT regress this
  back to `std::async` without understanding the Windows CRT
  finalization path — the process must be able to exit while the fetch
  thread is still in-flight.
- **Cache file is atomic via `.tmp` + rename.** A torn write just
  forces a re-fetch on the next invocation, not corruption. Cross-device
  rename falls back to `copy_file` + `remove`.
- **Commit trailer block must be contiguous.** Version-bump + skill
  trailers live on the tip commit. Do NOT split with blank lines —
  `git interpret-trailers --parse` treats them as non-trailers.

## Mode enforcement + pending-upgrade

All four `update.mode` values are wired into the dispatch path in
`pulp_cli.cpp`, including auto-mode staging and Windows tombstone
cleanup. Key layout:

- **`tools/cli/update_mode.{hpp,cpp}`** — pure-logic core: `Mode` enum,
  snooze read/write, pending-upgrade JSON round-trip, tombstone path
  helpers, mode-specific banner composers, decision helpers
  (`decide_prompt_banner`, `should_stage_auto_download`). No
  `cli_common` link dep — same standalone-test pattern as
  `update_check`. Unit tests in
  `test/test_cli_update_mode.cpp` mock the filesystem via per-test
  tmpdirs and inject time via explicit epoch-seconds arguments.
- **`tools/cli/pulp_cli.cpp`** — `maybe_emit_update_banner_and_refresh`
  now consumes `update_mode`. Decision tree:
  - `off` → zero I/O, zero network, zero banner.
  - `prompt` → one-shot banner per new version (Slice 2 behavior,
    preserved); 24h snooze via `~/.pulp/update-snooze` when it's set
    (writes happen from `cmd_config` on mode-change and from the
    `/upgrade` Claude skill on user decline — the dispatch path
    never writes the snooze itself, it only reads it).
  - `manual` → one-liner per new version ("Run `pulp upgrade` when
    you're ready."), suppressed after `banner_shown_for_version`
    matches.
  - `auto` → writes `~/.pulp/pending-upgrade`, prints "downloaded,
    will complete on next invocation". The actual binary swap lives
    in `cmd_upgrade` — Slice 5 does NOT download in the background
    thread, only stages intent via the marker file. This preserves
    Section G's "no binary is ever replaced without the user's
    session touching `pulp` again".
- **`tools/cli/cmd_config.cpp`** — `pulp config set update.mode ...`
  now clears `~/.pulp/update-snooze` as a side effect. Reason: a mode
  change is itself an act of re-engagement with update management,
  so an existing 24h snooze would otherwise silence the new mode's
  behavior. Also adds the `update.bump_projects` allow-list entry
  (values: `prompt | auto | off`, default `prompt`) used by the
  post-upgrade project-bump nudge.
- **Banner shapes** (locked, tested verbatim in `test_cli_update_mode.cpp`):
  - manual: `Pulp vX.Y.Z available (you have vA.B.C). Run \`pulp upgrade\` when you're ready.`
  - auto staged: `Pulp vX.Y.Z downloaded. The upgrade will complete on your next \`pulp\` invocation.`
  - auto completed: `Pulp CLI upgraded to vX.Y.Z. Run \`pulp upgrade --notes\` to see what changed.`

Gotchas specific to Slice 5:

- **Windows tombstone pattern (`*.pulp.old`).** The swap in
  `cmd_upgrade` on Windows can't overwrite a file-locked running exe
  in place. The rustup/pip/Python pattern is: `MoveFileEx(exe,
  exe.pulp.old, REPLACE_EXISTING)` (rename-out the old bytes),
  then copy the new binary into the original path. On the NEXT
  invocation of the new binary, `cleanup_tombstone()` deletes the
  `.pulp.old` file. macOS/Linux overwrite the running inode fine —
  `cleanup_tombstone()` is a no-op there. Always call cleanup from
  the dispatch hook (top of `main`) so the sweep is universal.
- **Never replace the binary mid-command.** Design Section G is
  explicit: the auto-mode dispatch path only stages — it must not
  call `cmd_upgrade` directly or start a download that can race
  `main()`'s exit. The staging path here is intentionally a
  marker-write + user-facing notice, not a network fetch.
- **`decide_prompt_banner` is pure.** Never call it from the snooze
  write path — it'd double-count the banner against the
  `banner_shown_for_version` counter. The snooze file is written by
  (a) `cmd_config` on mode change (as a clear) and (b) the
  `/upgrade` Claude skill on explicit decline. Nowhere else.
- **`update.bump_projects` is consumed after successful upgrade.**
  `prompt` and `auto` print the `pulp project pin --all` hint, while
  `off` stays quiet. Keep
  `cmd_config` validation, the `cmd_upgrade` hook, `docs/reference/cli.md`,
  and shell-out coverage in sync.

## Migration notes + `pulp upgrade --notes`

`cmd_upgrade` carries an embedded, per-release migration index. The table is generated at CMake configure time from
`docs/migrations/*.md` and compiled into the binary so upgrade notes
are always in lock-step with the shipped version — no runtime
download, no filesystem scan.

Key layout:

- **`docs/migrations/vX.Y.Z.md`** — one file per release with notes
  worth surfacing. TOML frontmatter fields: `version` (required),
  `breaking` (bool), `applies_if` (expression string), `summary`.
  `docs/migrations/README.md` is the schema reference; the codegen
  skips it. Only write a note when a reasonable pro developer needs
  to change code / config / habits — not every PR. A PR never writes
  this file itself: it writes `docs/migrations/unreleased/<topic>.md`
  (`breaking` + `summary` only), and the version-at-land bump that
  assigns the SDK version folds it into `v<assigned>.md`
  (`tools/scripts/fold_migration_notes.py`). A guessed `vX.Y.Z.md`
  goes stale whenever another release lands first.
- **`docs/migrations/unreleased/*.md`** — validated by the codegen
  (refused if it sets `version` or `applies_if`) but not embedded,
  because no released CLI can be upgraded to it yet.
- **`tools/scripts/build_migration_index.py`** — standalone Python
  codegen. Parses the TOML frontmatter, escapes the Markdown body for
  C++ string literals, sorts entries by parsed semver, and writes
  `tools/cli/generated/migration_index.cpp`. Runs from
  `tools/cli/CMakeLists.txt` via `add_custom_command`; also invokable
  directly for iteration. A long text becomes several adjacent literals:
  MSVC before 14.51 (all of Visual Studio 2022) rejects one of more than
  16380 bytes, and the hosted release runner has a newer compiler, so CI
  would not notice.
- **`tools/cli/migration_index.hpp`** — schema (`MigrationEntry`),
  `EvalContext`, `evaluate_applies_if`, `entries_for_hop`,
  `applicable_entries`, `render_notes_text`, `render_notes_json`.
  Link-free from `cli_common` (same pattern as `version_diag` /
  `update_check`).
- **`tools/cli/migration_runtime.cpp`** — evaluator + renderers. The
  generated `migration_index.cpp` defines only the data table so
  `migration_runtime.cpp` is the single TU unit tests build against
  (the test provides its own stub `kMigrationIndex`).
- **`pulp upgrade --notes [--json] [--from X --to Y]`** — new flag.
  No network, no binary swap. `--json` is stable-shape for Slice 4
  (`/upgrade` Claude skill); do NOT rename the keys (`from`, `to`,
  `entries[].version|breaking|summary|applies_if|body`) without
  bumping the skill.

`applies_if` grammar:

```
expr    := or
or      := and ("||" and)*
and     := cmp ("&&" cmp)*
cmp     := ident op version | "(" expr ")"
ident   := "cli_version_from" | "cli_version_to"
op      := "<" | "<=" | ">" | ">=" | "==" | "!="
```

Fail-closed semantics: unknown idents, malformed expressions, or
unparseable context versions all evaluate to false (so a bad note
doesn't noise the output). Empty expression matches every hop.

Gotchas:

- **Version literals in `applies_if` have optional `v` prefix, but
  the lexer requires `v` to be followed by a digit.** `vnull` is
  NOT a version; it's an identifier (and fails closed). If you need
  a plain `v`-prefixed literal, make sure the next char is `0-9`.
- **`from` is exclusive, `to` is inclusive.** `entries_for_hop(A, B)`
  returns entries with version strictly `> A` and `<= B`. Stepping
  `--from 0.27.0 --to 0.27.0` returns zero entries. This is
  intentional — a no-op hop prints "No migration notes apply."
- **`docs/migrations/README.md` is excluded from the index.** It's
  the schema reference, not a migration note. Don't rename it without
  updating `build_migration_index.py`.
- **Generated `.cpp` lives under `${CMAKE_BINARY_DIR}/` — it is NOT
  checked in.** The source of truth is `docs/migrations/*.md`.
- **Duplicate `version = "X.Y.Z"` across two files is a hard error.**
  The codegen exits 2 and CMake fails to configure. Rename one.
- **MSVC transitive-include hygiene.** `migration_runtime.cpp`
  explicitly `#include <cstddef>`, `<sstream>`, `<string>`, `<vector>`,
  `<tuple>`. Don't rely on libc++ giving you those transitively.

## SDK cache filenames — version pin

`pulp install` (and the underlying `pulp cache fetch skia`) used to write
the downloaded SDK tarball to `~/.pulp/cache/pulp-sdk-<platform>.tar.gz` —
unversioned. The cache-hit path checked only `fs::exists()`, so a stale
tarball from a prior release would silently shadow a fresh download and
the CLI would "install" yesterday's SDK without warning. The fix pins the
SDK version into the filename:

```
~/.pulp/cache/pulp-sdk-v0.92.0-darwin-arm64.tar.gz
```

Plumbing:

- `tools/cli/sdk_cache_paths.{hpp,cpp}` — two helpers,
  `sdk_tarball_filename` and `legacy_unversioned_sdk_tarball_filename`.
  Standalone TU (no `cli_common` deps) so the unit test
  `test/test_cli_sdk_tarball_filename.cpp` can link them without dragging
  in pulp::runtime / pulp::platform. Same pattern as `version_diag` and
  `fetchcontent_cache`.
- `tools/cli/cmd_misc.cpp` `cmd_cache` `fetch skia` branch — calls
  `pulp::cli::sdk_tarball_filename(PULP_SDK_VERSION, platform)` for the
  local cache filename. GitHub release assets are still uploaded with the
  unversioned filename (the version lives in the URL path segment), so
  the remote URL uses `legacy_unversioned_sdk_tarball_filename` only as
  a *filename component of the URL*, not as a local cache key.
- Best-effort legacy cleanup — if `~/.pulp/cache/pulp-sdk-<platform>.tar.gz`
  exists from a pre-#1814 install, the fetch path removes it before
  resolving the versioned filename, so stale tarballs don't sit in
  `~/.pulp/cache/` forever. `std::error_code` is used to skip silently
  on permission / mount errors.
- User-facing output — both "fresh download" and "cache hit" paths now
  print the SDK version explicitly: `SDK v0.92.0 (includes Skia) already
  cached at …` / `Downloading SDK v0.92.0 (Skia binaries for …)`.

Gotchas:

- **Download on Windows through `powershell_download()`**
  (`tools/cli/powershell_download.hpp`). A plain `Invoke-WebRequest` draws a
  progress bar that made the SDK take about eight minutes instead of seconds.
- **Move an unpacked SDK, do not copy it.** `move_directory_contents()`
  (`tools/cli/move_directory.hpp`) renames it into `~/.pulp/sdk/<version>`, which
  is on the same volume. A copy writes thousands of files a second time, and on
  Windows that is a large part of a first `pulp create`.
- **Don't compare the local filename against the URL filename.** They're
  intentionally different — local pins the version (so cache lookup
  misses on stale tarballs), URL doesn't (because that's the GitHub
  release-asset shape). The version-pin contract is between cache lookup
  and cache write, not against the remote.
- **`pulp install` is the user-facing alias.** It calls
  `cmd_cache({"fetch", "skia"})` internally — fixing `cache fetch` fixes
  `install` automatically.
- **`pulp sdk install` is *not* the same path.** That's the Rust CLI's
  fall-through to `pulp-cpp sdk install` (see `pulp-rs/src/cmd/sdk.rs`);
  the C++ `cmd_sdk` is a different code path with its own per-version
  `~/.pulp/sdk/<version>/` layout. #1814 fix lives only in `cmd_cache`.
- **Rust SDK fallthrough must capture the whole subcommand tail.**
  `pulp sdk install --version X.Y.Z`, `pulp sdk install --local`, and
  `pulp sdk available` are C++ SDK branches today. The Rust front end
  must not let clap reject those flags/tokens before `cmd/sdk.rs` can
  delegate to `pulp-cpp`; keep `SdkArgs` as a trailing-var-arg capture
  and add parser tests for any new delegated SDK subcommand.
- **Checkout-backed SDK builds force dev probes off.** `ensure_checkout_sdk`
  configures local SDK builds with `-DPULP_ENABLE_AUDIO_PROBES=OFF` so
  `pulp sdk install --local` and checkout-backed standalone resolution do not
  export the dev standalone audio-probe surface in cached SDK artifacts.
- **`--profile forge-dev-vellum` is forge-dev in Vellum UI mode.** It passes the six
  Vellum UI mode options (the set CMakeLists.txt requires together) plus
  `PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF=OFF` and `PULP_VELLUM=pinned`, under its
  own `forge-vellum-v1` root. The other profiles pass
  `PULP_UI_FROM_VELLUM_IN_TREE=OFF` explicitly, because their validator refuses
  the mode and the source default can differ per platform. Two traps: `PulpVellumResolve.cmake` prefers a
  Vellum from the caller's `CMAKE_PREFIX_PATH` or `Vellum_DIR` over the pinned
  release, so the configure runs under `env -u` for those (and `PULP_UI`,
  `PULP_VELLUM`); and the C++ validator only reads markers, so the install also
  runs the release SDK's `bundle_vellum_sdk.py` and
  `check_vellum_sdk_staging.py --archive` to prove the bundled Vellum matches the
  pinned archive file by file. Profile-specific identity lines and provenance
  keys are appended only for this profile, so forge-dev and trace prefixes keep
  their fingerprints (pinned in `test_cli_local_sdk_profile.cpp`); a field added
  to every profile's identity text moves every existing prefix. The mode leaves
  `pulp-import-design` unbuilt, so the `sdk_capability_handoff.py` stamp (which
  hashes it) cannot run; `requires_capability_handoff()` exempts this profile at
  all three call sites (stamp, prefix reuse, publish race), and the provenance
  says `design_importer_executable: false`. Two checks that pass on a planted
  fixture failed only in a real install: `Pulp::render` is not in
  `PulpTargets.cmake` in this mode (PulpVellumUiCompat.cmake defines it), and the
  handoff. Run the real install after changing this profile.
- **`--profile forge-dev` is an immutable development SDK, not a release
  shortcut.** `pulp sdk install --local --profile forge-dev --print-path`
  requires a completely clean committed Apple Silicon checkout, creates a
  temporary detached clone of that exact commit, prepares the normal external
  dependencies inside the snapshot, and addresses the install by full source SHA
  plus a profile/toolchain/dependency fingerprint under
  `$PULP_HOME/sdk-dev/forge-v1/darwin-arm64/`. It configures Release arm64 with
  GPU + design import ON and audio probes + in-plugin inspector OFF, then
  requires Skia, AU, VST3, CLAP, and the standalone format runtime before an
  atomic staging rename. The root `sdk-provenance.json` always carries
  `kind=development` and `distribution_eligible=false`; release consumers must
  fail closed on that marker. `PulpSdkProvenance.cmake` exports the canonical
  CMake contract, and `pulp ship package|notarize|release|share` rejects a
  development SDK recorded in the consumer cache. The source checkout's
  `project(Pulp VERSION ...)` is authoritative (`--version` is refused).
  `--print-path` keeps stdout to the final prefix
  and sends build progress to stderr so command substitution is reliable.
  Inspect every native static archive with `lipo` after installation.
  Replace Pulp-owned universal archives with their arm64 slice. Preserve
  the exact bytes of copied, lock-bound `external/skia-build` archives.
  A missing native arm64 slice fails publication. The `forge-dev-vellum`
  profile also bundles WebAssembly libraries under the pinned Vellum
  version's `web/view/lib`. Only archives containing exclusively WebAssembly
  objects skip `lipo`. Inspect each object and keep the mandatory byte
  comparison with the release archive on publication and on every reuse,
  including a concurrent publication. Leave an existing prefix untouched
  when its archive is missing or the check fails. The profile also validates WebView,
  and records `features.webview=true` in `sdk-provenance.json`, so imported
  WebView-backed designs can be built by downstream forge consumers without
  silently relying on the source checkout.
  Do not turn this into runtime DSP loading: the downstream plugin still
  recompiles against the exact printed `Pulp_DIR`, preserving header/library
  coherence. Profile policy lives in `local_sdk_profile.{hpp,cpp}`; build and
  atomic-publish orchestration stays in `local_sdk_install.{hpp,cpp}` rather
  than growing the general `cli_sdk.cpp` module.
- **If you bump `PULP_SDK_VERSION`, you do NOT need to manually
  invalidate `~/.pulp/cache`.** The new version means the filename
  misses on the old cache and the user gets a fresh download
  automatically.
- **`pulp create` defaults to `CMAKE_BUILD_TYPE=Release`; `--debug` opts in** (2026-05). Was Debug-default historically, which silently produced ~5-10× slower binaries because `pulp build`'s incremental configure doesn't re-pass `-DCMAKE_BUILD_TYPE` (so the create-time value sticks for the project's lifetime). Two call sites in `cmd_create.cpp` both honor the flag — keep them in lockstep when adding new configure paths. Intentionally NOT mirrored:
    - `cmd_project.cpp`'s `bump --verify-build` keeps Debug — throwaway verify build, faster compile, binary isn't run.
    - `validate-build.sh` keeps Debug — that's the validator's job (catches debug-only assertion failures).
    - `cli_common.cpp`'s SDK install path already used Release.
  Follow-up scope (not done yet): `pulp build --debug` / `--release` that force a reconfigure of an existing `build/` directory.
- Standalone `pulp create` passes `-G Ninja` when `configure_ninja_available()`
  and the build dir has no `CMakeCache.txt`, matching `pulp build`'s fresh
  configure; before that it silently got Makefiles unless `CMAKE_GENERATOR` was
  set in the caller's shell.
- Standalone `pulp create` configure/test shell commands live in
  `tools/cli/create_build_commands.{hpp,cpp}` so path quoting is tested without
  running a full scaffold build. Keep every path-bearing command argument
  quoted via the shared `tools/cli/shell_quote.{hpp,cpp}` helper, including
  `-S`, `-B`, `-DCMAKE_PREFIX_PATH=`, and `ctest --test-dir`; users can pass
  `--output` paths with spaces.
- **`pulp sdk available` + newer-SDK banner cache contract.** `pulp sdk available` shells out to curl for the GitHub `/releases?per_page=30` endpoint and parses `tag_name` entries — no JSON dep. `maybe_print_newer_sdk_banner(installed)` caches the latest release at `~/.pulp/cache/latest_release.txt` (line 1 = version, line 2 = Unix timestamp) with a 24h TTL and a 2s curl timeout. The cache is best-effort — if curl fails the banner just doesn't print this run. Wired into `pulp sdk status` only; `pulp build` and `pulp create` deliberately stay quiet on the hot path. To invalidate the cache: `rm ~/.pulp/cache/latest_release.txt`.
- **`tools/cli/cli_doctor_helpers.cpp` owns doctor check bodies** (2026-05, R2-4). The 971-line doctor block moved out of `cli_common.cpp` into its own TU. Public API (`DoctorCheck` struct + `run_doctor_*` functions) stays in `cli_common.hpp`; no new public header was added (Codex risk callout: don't replace one catch-all surface with another). When adding a new doctor check, edit `cli_doctor_helpers.cpp` only.
- **`pulp doctor list` + `--only <name>`** (2026-05, R2-8). `pulp doctor list` enumerates available checks; `pulp doctor --only <substring>` case-insensitive filter runs a subset. Works across modes (`pulp doctor android list`, `pulp doctor --only emulator`). Filter logic lives in `cmd_doctor.cpp`, not in the helpers TU — the `DoctorCheck` vector returned by `run_doctor_checks` already IS the registry. No new struct or registration step needed when adding a check.
- **Validator commands must suppress editor hosts.** Any CLI path that shells out to `auval`, `pluginval`, `clap-validator`, or `vstvalidator` must run the command with `PULP_DISABLE_PLUGIN_EDITOR=1 PULP_HEADLESS=1 PULP_TEST_MODE=1`. This is part of the launch-safety contract: validation should never open a native plugin editor or OS window on a user/agent machine.

## Build type — helper-backed tool builds default to Release (perf)

`ensure_repo_build_configured` (`cli_common.cpp`, currently used by the
`pulp design` configure path in `cmd_design.cpp`) passes
`-DCMAKE_BUILD_TYPE=Release` on a fresh configure. Previously it passed NO build
type, so CMake configured with no optimization (no `-O`, no `NDEBUG`) — an
unoptimized binary whose plugin editor/DSP feels sluggish in a DAW for the same
reason a Debug build does (confirmed 2026-05-22: ChainerSynth AU laggy
unoptimized, "super snappy" in Release). `pulp create` already defaults Release
with a `--debug` opt-in.

`pulp build` has its own configure path in `tools/cli/cmd_build.cpp`; do not
assume changes to `ensure_repo_build_configured` affect `pulp build`.

Notes for CLI maintenance:
- Override helper-backed fresh configures with `PULP_BUILD_TYPE=Debug` (read in
  `ensure_repo_build_configured`); it only applies on a FRESH configure — an
  existing `CMakeCache.txt` build type is left untouched (re-configure or wipe
  `build/` to change it). The helper prints `Build type: <type>`.
- The `PULP_BUILD_TYPE` value is `shell_quote`'d before it goes into the cmake
  command (the configure runs via the shell), like every other interpolated
  value there. Never concatenate a raw env value into a shell command string —
  a value like `Release; rm -rf ~` would execute.
- Don't reintroduce an empty/Debug default for plugin builds — plugins are
  perf-tested in a host, so unoptimized is the wrong default.
- Companion runtime signal: `decide_gpu_host` (core/format/gpu_host_select.hpp)
  logs `build=debug|release` on the `[plugin-gpu-host]` adapter line and warns
  once on Debug, so a host log immediately shows which build was loaded.

## `pulp build --install` + `--skip-validation`

The documented `build → validate → install` pipeline now exists as
real CLI flags rather than implied tooling. `tools/cli/cmd_build.cpp`
gained:

- `--install` — after a successful build, copy each format bundle to
  its per-format system folder (`~/Library/Audio/Plug-Ins/Components`
  for AU, `~/Library/Audio/Plug-Ins/VST3/` for VST3,
  `~/Library/Audio/Plug-Ins/CLAP/` for CLAP). The install runs the
  `cmd_validate(["--strict"])` gate first; a failing validator
  refuses to copy anything to the user's system tree.
- `--skip-validation` — debug-only escape hatch for adapter work. It
  is **only valid when paired with `--install`** (using it alone is
  rejected at parse time so users can't accidentally disable
  validation on a normal build). `--install + --watch` is also
  rejected — repeated installs from a watch loop would race the host.

Implementation lives in `tools/cli/install_paths_mac.{hpp,cpp}` and is
mediated through an `InstallEnv` interface so the 14 Catch2 cases in
`pulp-test-cli-install-paths-mac` can verify the mkdir → rm → cp
ordering, idempotency, and failure cases without writing to a real
`~/Library` tree. CLI-surface contract is pinned by 2 shellout cases
in `pulp-test-cli-ship-shellout`.

The Rust front-end (`experimental/pulp-rs/src/cmd/orchestrate.rs`) must
recognize `--install` and `--skip-validation` and delegate the install
branch to `pulp-cpp`; do not let either flag pass through to
`cmake --build`. If `--install` is paired with Rust-only
`--check-identity`, Rust runs the identity check first and strips the
identity flags from the delegated argv before handing the install path
to C++.

Gotchas:

- **rm comes before cp**, not the other way around. A leftover bundle
  with stale Info.plist can confuse the AU registrar even after a
  fresh copy. Tests pin this order.
- **Relative `$HOME` is rejected.** The destination resolver refuses
  any path that's not absolute under `$HOME/Library/Audio/Plug-Ins/`.
- **Plugin Install Policy applies.** See CLAUDE.md "Plugin Install
  Policy" — a plugin that crashes a DAW during scan is worse than no
  plugin at all. The validation gate is non-optional in normal use.

## `pulp ship auv3-xcodeproj`

Thin wrapper over `cmake -G Xcode` that generates an Xcode project
for an AUv3 target without disturbing the user's regular Ninja /
Makefile build dir. Surface:

```bash
pulp ship auv3-xcodeproj <target>                    # iphonesimulator (default)
pulp ship auv3-xcodeproj <target> --sdk iphoneos     # device
pulp ship auv3-xcodeproj <target> --sdk macosx       # macOS lane
pulp ship auv3-xcodeproj <target> --output build/xcode/MyPlugin
pulp ship auv3-xcodeproj <target> --open             # open in Xcode after gen
pulp ship auv3-xcodeproj <target> --dry-run          # print cmake invocation + governed build hint
```

Default output dir is `build/xcode/<target>-<sdk>`. The generated build hint
invokes the repository's `tools/ci/governed-build.sh` with the
`<target>_AUv3` target, preserving the host lease, QoS, watchdog, and
build-directory lock for the follow-up build. Configure does not use a separate
target-selector cache variable. iOS SDKs include
`tools/cmake/ios.toolchain.cmake` with the correct `IOS_PLATFORM` (OS for
device, SIMULATOR64 for simulator). macOS projects also contain the runnable
containing-app target `<target>_AUv3Host`. The full Xcode-project generation
flow plus device entitlement templates live in the `auv3` skill — this section
just pins the CLI surface so the slash command, docs, and skill stay in
lockstep.

## `pulp identity` — committed plugin identity lockfile

Track 3.12 (macOS plugin-authoring plan) introduced a Rust-side surface
for managing `.pulp/identity.lock`, the committed pin of each plugin's
host-visible identity (AU 4CC + manufacturer code, AAX product code,
optional VST3 FUID, optional CLAP id, version). Lives in
`experimental/pulp-rs/src/cmd/identity.rs`; schema doc at
`docs/reference/identity-lock.md`.

Surface:

- `pulp identity record [--allow-identity-change] [--dry-run]` —
  refresh the lockfile. Refuses to overwrite drifted entries without
  `--allow-identity-change` (the audit-trail flag a reviewer can grep
  in the commit message).
- `pulp identity check [--allow-identity-change]` — pure read; exit
  1 on drift, 0 with `--allow-identity-change`. CI-friendly.
- `pulp build --check-identity [--allow-identity-change]` — runs the
  check before the configure step so a drifted PR fails the whole
  build, not just a downstream gate. Wired in
  `cmd::orchestrate::build_with`.

Gotchas (lessons from the slice):

- **Empty recorded fields are NOT drift.** `vst3_fuid` and
  `clap_plugin_id` are optional today because the recorder doesn't yet
  scrape `Steinberg::FUID(...)` literals out of source files. The diff
  treats `recorded == ""` as "not yet pinned" — only non-empty
  recorded values that no longer match the current source trigger a
  failure. A future slice can teach `parse_plugins_from_text` to walk
  source-side identity declarations once the regex shape is locked in.
- **Single-file CMake scan.** `parse_plugins_from_cmake` reads the
  project's top-level `CMakeLists.txt`. Nested `pulp_add_plugin(...)`
  invocations under `add_subdirectory(...)` are out of scope today —
  add a CMake-tree-walker if real projects start hiding plugin
  declarations in nested files.
- **Lock file is reviewable.** TOML output is sorted by `target` and
  uses `to_string_pretty`, so `git diff .pulp/identity.lock` is
  always linear. Don't switch to `to_string` (compact) — the on-disk
  layout being readable is the whole point.
- **Two flag sites, same semantics.** `--allow-identity-change` works
  on both `pulp identity {record,check}` and `pulp build
  --check-identity`. Keep them in lockstep — the orchestrate path
  re-uses `cmd::identity::run(Check)` rather than re-implementing the
  comparison.

## Standalone host transport + MIDI + persistence (item 3.5)

`StandaloneApp` is the user-facing surface behind `pulp run`. As of
the 3.5 wiring it consumes three Pulp subsystems the way a DAW would
consume the equivalent host APIs:

- **`pulp::midi::MidiMessageCollector` (item 1.9)** — `ui_midi_collector()`
  is the lock-free SPSC path for UI / virtual-keyboard / scripting
  MIDI. The audio callback drains it into each block's `MidiBuffer`
  at the correct sample offsets via `drain_into(block_start_seconds,
  ctx.buffer_size, ctx.sample_rate)`. Hardware MIDI still goes
  through the mutex-guarded `pending_midi_` accumulator on the
  input-thread callback.
- **Built-in transport (item 1.3)** — `StandaloneConfig` carries
  `tempo_bpm`, `time_sig_numerator`, `time_sig_denominator`, and
  `transport_playing`. The audio callback populates
  `ProcessContext::tempo_bpm`, `position_beats`, `bar`, and
  `is_playing` from those values; `position_samples` advances on a
  rolling atomic counter so plugins read a monotonic timeline.
- **`pulp::state::ApplicationProperties` (item 1.2)** —
  `StandaloneApp::{save,load}_persisted_config(app_name)` round-trip
  the entire `StandaloneConfig` through the platform user-properties
  file. Keys are namespaced under `standalone.*` so they don't collide
  with plugin-owned state. Empty `app_name` is the documented
  "persistence disabled" sentinel — callers can opt out by passing
  `""`.

When extending the standalone surface (new `StandaloneConfig` field,
new transport field, new persisted key), update **both**:

1. The audio callback's `ProcessContext` population in
   `core/format/src/standalone.cpp` (so plugins see the new value
   immediately).
2. `save_persisted_config` / `load_persisted_config` (so the value
   survives a `pulp run` restart).

Test coverage lives in `test/test_standalone_transport_midi.cpp` —
add a case there when you extend either surface.

## Gotcha: `pulp create --ui vellum` must refuse an SDK without the bridge

A generated `--ui vellum` project calls `pulp_add_vellum_editor_package`, which
needs `Pulp::vellum` in the installed package. When the installed SDK (the SDK `pulp create`
resolves, or `CMAKE_PREFIX_PATH`) has a Pulp CMake package without that
target, `cmd_create` refuses before writing anything, so nobody is left with a
project that only fails later at configure. The shell-out test
`rejects an installed SDK without Pulp::vellum` covers it.

## Gotcha: MSVC caps a string literal at 16 KB (C2026) — split big embedded blobs

`tools/mcp/pulp_mcp.cpp` `tools_list_json()` embeds the whole MCP tools-list JSON
as one raw-string literal. MSVC errors `C2026 "string too big"` once a single
literal exceeds 16384 bytes, which broke the Windows CLI leg of
`release-cli.yml` (and thus releases) when the tools list grew. Clang/GCC have no
such limit, so it builds fine locally and only fails on the Windows release lane.
Fix: split into adjacent raw-string literals — `)JSON" R"JSON(` — which the
compiler concatenates (output byte-identical). Keep each chunk well under 16 KB;
when you add MCP tools, watch the literal size.

Generated timeline iteration tools are stateful within one `pulp-mcp` process:
`pulp_timeline_project_open` returns a bounded session identifier consumed by
apply/diff/undo/redo. Seven timeline operations retain stateless
`pulp::tool-timeline` entry points; diff/undo/redo are MCP-local
`DocumentSession` operations with no `pulp seq` session subtools. Keep their
generated names, explicit typed handler bindings, MCP-only parity rows,
membership tests, and required-argument tests aligned; do not
reimplement undo from a serialized project because the real undo groups live in
`DocumentSession`.

## `pulp validate --json` carries machine-readable evidence

The `--json` / `--report` output of `pulp validate` is a consumer contract, not
just a log dump. Both the `--target` path and the format-walk path emit an
aggregate `"summary"` (total/passed/failed/skipped) and an `"install_ready"`
bool derived from the install policy (no failures, and under `--strict` no
skips). CI and example harnesses key off these instead of scraping text — when
you add a validator or change the gate, keep `install_ready` consistent with the
command's exit code and update any consumer that reads the report.

## Any CLI command that emits a build must bound its parallelism

When a command shells out to `cmake --build` / `ctest` / `make`, route the job
count through the tartci lease helpers in `tartci_lease.{hpp,cpp}`:
`TartciAgentBuildLease::acquire()` returns `jobs()` (a host lease when tartci is
present, else the tier-0 default `tier0_default_build_jobs()` =
`min(cores, RAM_budget / 1.5 GiB)`), and `cap_cmake_build_parallel_args()` /
`ScopedBuildParallelEnv` inject it. Never emit a bare `--parallel` (unbounded
`make -j`): honor an explicit `PULP_BUILD_JOBS` if set, else fall back to
`tier0_default_build_jobs()`. `build_parallelism_guard.py` fails CI on a bare
`--parallel`/`-j` anywhere under `tools/cli/`.

For an already-configured, one-shot CMake build, use
`run_governed_cmake_build()` rather than assembling another shell command.
`pulp create` uses it after either standalone or in-tree configure;
`pulp project bump --verify-builds` uses `GovernedBuildOutput::Quiet` so its
rollback and output contract stay intact. Pass the project root and build
directory separately: the helper quotes paths and arguments, takes the lease,
caps jobs, and applies QoS, watchdog, and the build-directory lock. Do not use
`BuildPlan::select_and_build()` for these paths: its focus/migration behavior
and spinner output change their command contracts.

## Standalone render seam for headless RT / audio tests

`StandaloneApp`'s device-callback body lives in a private
`render_audio_block(input, output, ctx)` (the device lambda is a one-line
wrapper), and the device-independent buffer/probe prep is split into
`prepare_render_state()`. A test can therefore drive the exact render path
WITHOUT opening a real audio device — `prepare_render_state()` then
`render_audio_block(...)` via `friend struct StandaloneRenderTestAccess` (see
`test/test_standalone_rt.cpp`, which asserts the path is allocation/lock-free
under the RT trap build). Keep the extraction behavior-preserving — the full
standalone suite (start/apply-config/transport) is the regression gate.

Direct test-signal output must reuse the block generated for processor input.
Keep the processor call so MIDI and transport still arrive. The callback test
in `test/test_standalone_rt.cpp` compares a known sine against uneven blocks
and a repeated generator reset at 44.1, 48, 96 and 192 kHz.

## A CTest case that shells out to a CLI command must not require `planning/`

The `planning` submodule is private and optional — a public clone, a fresh
worktree, and every CI runner can be missing it. So a `add_test(... COMMAND
pulp-cli <cmd>)` whose command reads something under `planning/` will fail on
those checkouts, and if it lands it turns the required macOS gate red for every
open PR until it is fixed.

`pulp minos sweep` and `pulp minos publish-runbook` read
`planning/sdk-consumers/consumers.yaml`. Their CTest cases pair the usual
`PASS_REGULAR_EXPRESSION` with a skip keyed on the script's own message:

```cmake
set_tests_properties(cli-minos-sweep-dryrun PROPERTIES
    PASS_REGULAR_EXPRESSION "Planned sweep:"
    SKIP_REGULAR_EXPRESSION "consumers registry not found")
```

CTest checks the skip regex before the pass regex and before the exit code, so a
missing registry reports `Skipped` with the reason visible, while a checkout that
*has* the registry still asserts the real output. Never spell the degradation as
a second `PASS_REGULAR_EXPRESSION` — that greens a genuinely broken tool.

The skip is only as strong as the agreement between the script's wording and the
CMake property. `tools/scripts/test_minos_registry_absent.py` asserts both ends:
the scripts really print the phrase, and the CMakeLists really keys its skip on
it. Extend that test when you add another registry-reading CLI test.

## A CTest case that asserts a clean source tree must lock out the mutators

`cli-gpu-clean-agent-preparer-contract` passes `-DSOURCE_ROOT=${CMAKE_SOURCE_DIR}`,
so it asserts the **live checkout** is pristine — not a copy, not a fixture. Any
test that rewrites a tracked file while it runs will therefore be observed by it,
and the contract refuses with a dirty-tree error that names the *other* test's
file. The failure lands on the required macOS gate, looks like a defect in the
contract, and reproduces on no developer machine because it needs `-j` contention
to widen the window.

Two self-tests deliberately mutate tracked sources and restore them afterwards;
both hold `RESOURCE_LOCK agent-capability-manifest-source`. A reader of global
tree state must join that same lock:

```cmake
set_tests_properties(cli-gpu-clean-agent-preparer-contract PROPERTIES
    RESOURCE_LOCK "pulp_gpu;agent-capability-manifest-source")
```

`RESOURCE_LOCK` takes a list, so a test can hold several locks at once — adding
one does not cost the other. The rule generalizes: **whenever you register a test
that asserts repository-wide state, give it the mutation lock, and whenever you
register a test that writes a tracked file, take that lock.** Never resolve this
by relaxing the cleanliness assertion; the assertion is the point, and the
scheduler is what was wrong.

The tell that you are looking at this and not at a real dirty checkout: the
failure is intermittent across unrelated PRs, and a `--repeat until-pass:2` retry
fails identically about a second later — still inside the same mutation window,
which is what makes an environmental failure read as deterministic.

## An MCP tool's exit code is a real signal — do not throw it away

`mcp_shell::exec()` returns only stdout, and it surfaces a failure *only when the
command printed nothing*. The MCP render path also appends `2>&1`, folding stderr
into stdout. Together those mean a command that **fails while printing a
well-formed report** — a validation gate, a latency proof, anything that can
legitimately DISPROVE something — reaches the agent as a success.

When a command's exit status carries meaning, use **`exec_with_status()`** and map
a nonzero status onto an MCP error. Reading only the artifact is not enough: the
artifact's *existence* is not the result. `handle_audio_render` does this for
`latency: true` — a disproven latency comes back as an error carrying the evidence,
never as a payload the caller has to remember to inspect.

Plain `exec()` is still correct for commands whose output *is* the whole result.

## CLI shared primitives: one home each

- **External command arguments:** GitHub/API output and CLI arguments must cross
  process boundaries as an argv vector through `pulp::platform::ChildProcess`
  or `pulp::platform::exec`; never concatenate them into a string passed to
  `system()`/`popen()`. This is load-bearing for `pulp pr`, `pulp macos`, and
  `pulp overflow`, where branch names and repository variable values are remote
  data. `pulp doctor --fix` executes only a small allowlist of single-command
  remediation argv; multiline or shell-composed guidance remains manual.
- **JSON escaping:** use `tools/cli/json_writer.hpp` (`json_escape` / `json_string`). It is
  header-only so standalone test targets need no link change. There were 17 hand-rolled
  copies, several of which did not escape control bytes; do not add an 18th.
- **Shell quoting:** use `shell_quote()` from `cli_common.hpp`. `cmd_ship.cpp` previously
  mixed three idioms including raw `'"' + path + '"'` concatenation on the signing-key and
  `gh secret set` paths. Never concatenate quotes around a path you shell out with.
- **Home directories are NOT one concept.** `pulp_home()` (cli_common) is the user-facing
  root (`%USERPROFILE%\.pulp` on Windows; missing HOME is an error). `tools_install_home()`
  (tool_registry) is the managed-tool install root (`%LOCALAPPDATA%\Pulp` on Windows; falls
  back to a temp dir when HOME is unset). They were both once named `pulp_home` with
  different contracts — a silent two-sources-of-truth for a filesystem-layout invariant.
  Pick deliberately; do not "unify" them without deciding the Windows root + fallback.
- **Every C++ `cmake --build` goes through one wrapper chain.** `pulp build`,
  `pulp loop`, `pulp dev` and the watch-loop rebuild in `cli_common.cpp` each run
  `apply_build_dir_lock(apply_agent_build_watchdog(apply_agent_build_qos(cmd, qos), jobs,
  active), project_root, build_dir)`. The lock is outermost: it runs the checkout's
  `tools/ci/build_dir_lock.py --no-wait`, the same flock `governed-build.sh` takes, so a
  second build into a live tree exits 75 and names the holder whichever CLI started
  either one. A new build site that skips the chain races the others silently.

## Exit 2 means "could not measure" — keep it distinct from failure

`audio compare` and `audio validate` both return **2** when an analyzer refuses:
the input made the measurement meaningless, so it declined rather than answered.
`1` stays "an error, or a check that ran and failed", `0` stays success. A script
has to tell "your plugin is bad" from "I could not measure your plugin" — those
call for different responses, and collapsing both into 1 destroys the
distinction the analyzers went to some trouble to draw. New verbs that wrap a
refusing analyzer should follow the same mapping.

For paired measurements, keep `audio validate doctor --phase` and
`pulp_audio_validate` on the same Doctor report. Preserve `exit_code` and
each reading's availability on failures. A gap can invalidate unwrapped
phase while leaving usable group delay. Test both gates, the top-level help
path and MCP from a directory outside the checkout.

For `doctor --latency`, reuse `LatencyEvidence` and the render evaluators.
Keep measured, reported and intended samples distinct. A caller-supplied
report leaves host observation unobservable. Preserve explicit zeroes and
refuse a silent scoring window even when only one delay nulls perfectly.
Require one marker region in each saved file. Controlled renders can
use the first output onset for a known multi-tap response.

Keep `audio validate compare` and `pulp_audio_validate` operation `compare`
on the same verdict. The CLI takes reference then candidate. MCP `file` is
the candidate. Check the same gain error at two dBFS limits. A shifted
impulse should pass `spectral` and fail `null`. Preserve the human null
output. The separate `pulp_audio_compare` tool stays advisory.

The loudness doctor follows the same envelope. Use a strict finite parser for
new limits so an empty token or an underflow such as `1e-400` cannot become
zero, and keep the existing parser for legacy doctor verbs. Include the shared
Doctor `schema_version`, `analyzer`, and basename `scenario` fields. Omit
unavailable numeric readings on exit 2, keep the per-reading availability
reasons, and redact absolute input paths from JSON reasons unless an explicit
absolute-path mode exists. The default BS.1770 channel order is
L/R/C/LFE/Ls/Rs/Lrs/Rrs for supported layouts, with LFE excluded from
loudness. Pair the CLI controls with the `pulp_audio_validate` MCP route.

Check `--lra-max 15` with a 1 kHz sine at −12 dBFS for 6 s then −33 dBFS
for 12 s. Expect 21 LU and exit 1. Using integrated LUFS to gate LRA
discards the quiet section and can yield a false pass. Derive the threshold
from the mean energy of eligible three-second windows. Preserve the real
frame count when completing a partial hop.

Catch the refusal narrowly. The spectral analyzers throw `std::invalid_argument`
from `require()` and nothing else — no other exception type reaches the CLI from
that layer. Catching every `std::exception` would relabel a genuine bug, or a
`bad_alloc`, as a polite "cannot measure"; let the unexpected crash loudly.

Surface the analyzer's own message verbatim. It already names the input problem
and the fix ("use a shorter fft_length"); a vaguer wrapper is strictly worse.

## `audio sampler-mip` is the production sidecar builder

`pulp audio sampler-mip build <source>` owns streamed-sampler mip production.
Keep its reusable format, loader, and builder in `pulp::audio`; the CLI is only
argument parsing and reporting. Payload filenames must include both source and
payload SHA-256 identities. Publish payloads before the manifest, replace the
same-directory manifest by atomic rename, and self-verify through the production
loader before returning success. Mirror flag changes in
`docs/status/cli-commands.yaml`, `docs/reference/cli.md`, and the audio-harness
skill. This nested audio verb intentionally has no slash-command or MCP mirror.

**A test for this must tell a refusal from a crash.** An uncaught exception dies
with exit -1 while libc++abi prints the message on stderr anyway — so a test
asserting only "nonzero exit and the message is present" passes on the crash and
proves nothing. Assert the exact code, and that stderr carries no termination
banner.

## `audio spectrogram` / `audio waveform` are display-only image verbs

`pulp audio spectrogram <file> --png <out>` and `pulp audio waveform <file>
--png <out>` draw a PNG and write a `pulp.audio.image.v1` sidecar beside it.
They exist so an agent can *look* at a render; nothing they emit may feed a
verdict, and the MCP tools (`pulp_audio_spectrogram`, `pulp_audio_waveform`)
and the Quality Lab's `advisory.artifacts` block inherit that contract. The
rasterizers live in `tools/audio/analysis` (`spectrogram_raster.hpp`,
`waveform_raster.hpp`, `raster_image.hpp`); the verbs in `tools/cli/` only
parse flags, stream the input and write files, through the shared
`cmd_audio_image_common.{hpp,cpp}`.

Gotchas:

- **Input streams through `MemoryMappedAudioReader::read_frames` in windows.**
  Never route these verbs through `read_audio_file` / `decode_wav`: the WAV
  decoder caps at 100,000,000 frames, and the shell-out suite renders a
  sparse 70-minute WAV that it refuses. `read_frames` fills the first N
  channels, so reaching channel k means passing k+1 buffers.
- **Exit 2 means nothing to render** (zero frames, or a range shorter than one
  FFT), distinct from exit 1 (usage or I/O). Keep the mapping the other audio
  verbs use; see "Exit 2 means could not measure".
- **Sidecar paths are basenames by default.** `--absolute-paths` is the only
  way a full path reaches the JSON, and the footer burned into the pixels is
  always the basename. A test asserts the temp directory never appears.
- **Float above 0 dBFS is reported, not normalized.** `true_peak` is the
  unclamped sample peak over the rendered range (`method: sample_peak`, not an
  oversampled inter-sample peak); the image clamps and marks the column.
- **Goldens live in `test/fixtures/audio/images/`** and are compared through
  ImageIO on macOS only (the required gate); regenerate with
  `PULP_AUDIO_IMAGE_WRITE_GOLDENS=1 ./build/test/pulp-test-audio-image-raster "[golden]"`.
- **`confirm_failure.sh --subject build/tools/cli/pulp-cpp` covers
  `cmd_audio_image_common.cpp`.** `pulp-test-cli-audio-image` shares libc++ and
  header-inline definitions with the CLI source but does not link it. Run the
  loop with `--target pulp-cli`.

## `audio heritage` owns sampler-profile interchange and evidence renders

`pulp audio heritage <validate|canonicalize|inspect|render>` is the neutral,
versioned interchange surface for sampler Heritage profiles. Keep profile
parsing, canonical JSON, validation, digesting, and rendering in `pulp::audio`;
the CLI should remain argument parsing, atomic output, and stable reporting.
Mirror any verb or flag change in `docs/status/cli-commands.yaml`,
`docs/reference/cli.md`, and the `heritage-profile` skill. This nested audio
verb intentionally has no separate slash command or MCP mirror.

`canonicalize` is the import/export normalization boundary: it must parse and
validate before atomically writing canonical schema-v3 JSON. `render` must keep
the profile, fixture, WAV, and report paths distinct, execute record-commit as
its separately reported transaction, and emit a deterministic evidence report
through the same production profile/runtime path that consumers use.

## `content validate` verifies sample banks against real files

`pulp content validate` checks `exports.sampleBanks` by parsing each
`pulp.sample-bank.v1` manifest and then verifying every referenced audio file:
paths stay confined to the content-pack root, symlinks are rejected, and each
lowercase SHA-256 must match the bytes on disk. Keep that logic in
`pulp::audio::validate_sample_bank_content`; the CLI should only marshal paths
and report issues.

**A packed `.pulpcontent` archive cannot be validated in place.** Hash and
path-confinement checks need real files, so the archive is extracted to a
temporary root first and validated there. Skipping the extraction silently
downgrades a bank to "declared but unverified" — a pack whose audio does not
match its manifest would then install cleanly. Mirror any verb or flag change in
`docs/status/cli-commands.yaml`, `docs/reference/cli.md`, and the `content`
skill.

## Containment guards must resolve symlinks

`pulp create` refuses to scaffold a standalone project inside the Pulp checkout.
That guard is a path-containment test, and a containment test that compares
paths *as spelled* fails OPEN: answering "outside" lets the refused work happen.

macOS ships the shape that breaks it — `/tmp` is a symlink to `private/tmp` — so
a checkout under `/tmp` had every containment test answer "outside" for paths
plainly inside it, and `pulp create --output <inside the repo>` scaffolded the
project and exited 0.

Resolve symlinks on BOTH sides before comparing: `std::filesystem::weakly_canonical`
in C++, and in Rust canonicalize the deepest existing ancestor and re-append the
rest (`fs::canonicalize` alone fails on a directory that does not exist yet,
which is the normal case here).

**There are two CLIs and they each have their own copy of this logic.** The
user-facing binary is the Rust one (`build/pulp`,
`experimental/pulp-rs/src/cmd/create/create_output.rs`); `build/tools/cli/pulp-cpp`
is the C++ delegate (`tools/cli/cli_common.cpp`). Shell-out tests resolve
`build/pulp` FIRST, so a fix applied only to the C++ side builds clean, passes a
manual `pulp-cpp` invocation, and changes nothing about the failing test. Fix and
test both.

Note `tools/cli/cli_fs_util.cpp` carries a third `path_is_within` used for
archive-extraction containment. It is still lexical-only; its callers currently
pass pre-canonicalized paths, but it is the same fail-open shape if that ever
stops being true.

## DPR measurement CLI targets use typed evidence

`pulp-gpu-dpr-native-measurement` is a tooling-only target, but its request and
receipt are still a versioned CLI protocol. Keep manifest expectations
independent from observations: the request freezes the logical point and target;
the producer reports the physical event, recovered logical point, and actual
hit. Every raw metric declares `measured`, `derived`, or `unavailable`, and an
unavailable metric has no samples or invented percentile. GPU timing requires
five baseline plus five eight-times-known-work calibration trials. Fidelity
requires two independently hashed same-content captures and numeric similarity,
text, and stroke observations. Update the runner, both adapters, contract tests,
and the mapped validation/skill docs together when this protocol changes.

## A new browser-capture module must be registered for `pulp upgrade`

`tools/import-design/browser_capture/` is a module graph the capture imports at
run time, and `pulp upgrade` copies it file-by-file from a hard-coded list —
`browser_capture_runtime_files` in `tools/cli/upgrade_install.hpp`. Adding a
`.mjs` there and not adding it to that list produces an installed runtime with
a hole in it.

The reason this is worth a note rather than being obvious: **the break does not
surface where the mistake was made.** The source tree is complete, every test
that runs the capture from source passes, and the install itself reports
success. It fails later, on an upgraded machine, as a module-resolution error
during a capture — which reads as a broken import rather than a short manifest.

The array's size is a literal beside the literal list, so bump both. Two tests
hold the line: one compares the C++ list against the on-disk manifest, the
other resolves the installed graph.

The A3 v2 verifier is fail-closed evidence tooling: its terminal result requires the canonical receipt on fresh protected `main`; caller-supplied head, protection, or check assertions are invalid input, not an offline mode.

The A5 clean-agent preparer has an exact Release-provenance boundary, while
Pulp's required macOS gate intentionally configures Debug. Its CTest contract
must therefore prove that a non-Release tree is rejected and run the complete
preparer journey only from a Release configuration. Do not relax the journey's
Release check to make the Debug gate green. Pass the generator kind and selected
CTest configuration explicitly: single-config Debug proves rejection, while a
multi-config registration is Release-only and installs Release explicitly.

## An SDK profile that enables a feature must also stage that feature's payload

`pulp sdk install --local --profile forge-dev` configures with
`PULP_ENABLE_DESIGN_IMPORT=ON`, which installs the browser-capture scripts —
but `PULP_NODE_RUNTIME_EXECUTABLE` defaults to empty, so for a long time every
forge-dev SDK shipped those scripts with no interpreter.

The failure mode is worth remembering because it is not the one you would
predict. It does not degrade design import at runtime; it stops the *consumer*
from configuring at all. Forge's `instrument/CMakeLists.txt` hard-fails on the
missing `bin/browser_capture-v1/node`, so the entire documented local-iteration
path — install a forge-dev SDK, point Forge at it with
`FORGE_ALLOW_DEVELOPMENT_SDK=ON` — could not reach a build. The error names a
missing file in the SDK, which reads like a corrupt install rather than a
profile that never staged it.

When adding or changing a profile in `tools/cli/local_sdk_profile.cpp`, check
each `PULP_ENABLE_*` you turn ON for a *payload* it implies, not just code. If
the release lane prepares something for that feature — grep
`.github/workflows/release-cli.yml` for the flag — the local profile almost
certainly needs the same preparation, or it produces an SDK that is subtly
different from a released one in exactly the way a developer will hit first.

The install path is `tools/cli/local_sdk_install.cpp`, which has the command
runners; `configure_arguments()` in the profile file is pure and should stay
that way, taking the resolved path rather than fetching it.

## `pulp audio inspect` exit codes and the MCP wrapper's reading of them

`pulp audio inspect` is a fact verb, so its exit codes are not pass/fail:
`0` a report was written, `1` bad arguments or an unreadable file (nothing on
stdout), `2` the leading bytes match no container it knows (the JSON report is
still on stdout with `container: "unknown"`). `pulp_audio_file_inspect` in
`tools/mcp/mcp_audio_tools.cpp` therefore treats exit 2 as success-with-report
and only exit 1 (or no output) as an error. If you add a new nonzero exit,
update that branch or the MCP tool will swallow a report as an error, or an
error as a report. `handle_audio_plugin_inspect` is the wrong template here:
it treats every nonzero exit as failure, which is right for a verb that proves
something and wrong for one that describes.

The `--raw` group refuses a partial description on purpose (every one of
`--format --channels --rate --endian --offset` or exit 1 naming the missing
flags). The MCP tool maps `raw_*` fields one-to-one and forwards them even when
incomplete so the CLI's refusal, not a second copy of the rule, is what the
agent sees. Keep it that way: one validator.

`--include-metadata-text` and `--absolute-paths` are opt-in redaction
reversals. Default output must never carry a path component or free text from
the file; `test_cli_audio_inspect.cpp` asserts both against a bext description
and the temp dir, and `test_audio_file_layout.cpp` asserts the report layer.
A new text-bearing region goes through `Builder::text` (the single policy
point) rather than a fresh `if (include_text)`.

## A capability answer that varies by argument needs its absence asserted too

`pulp seq capabilities` carries the built-in device catalog on its
**no-argument** object only; a `--writer-profile <name>` response deliberately
does not repeat it. The catalog rides the existing capability object rather than
getting a subcommand of its own, because "what may I author" is one question and
a client that has to ask twice will eventually ask once and author against half
an answer.

When a response's shape depends on its arguments like this, the CLI test must
assert the **absence** in the narrowed response as its control, not only the
presence in the broad one. A presence-only test passes identically whether the
field is conditional or unconditionally appended everywhere, so it cannot tell
you which one you shipped.

## `pulp audio render --in-channels/--out-channels` must reach the slot before prepare()

For CLAP, preserve the difference between an omitted input width and an
explicit `--in-channels 2`. After loading the slot in the worker, a silent
source with no declared audio inputs can use zero inputs automatically.
Verify that MIDI renders then match explicit `--in-channels 0` and that
explicit stereo and non-silent sources still fail on a zero-input plug-in.

When `plugin-inspect` disagrees with cached MIDI or sidechain flags, compare
the loaded instance with a fresh scan of the same descriptor. Test a matching
ID with absent port extensions as well as fallback to a different ID. The
matching load preserves supplied channel widths but clears stale routing
flags before reading the descriptor and the instance's extensions.

These flags are not just buffer sizing. An AU negotiates its stream format when it is initialized,
so the requested widths have to be handed to the slot via
`set_preferred_channel_layout(inputs, outputs)` *before* `slot->prepare(...)`. Without that the AU
initializes at its descriptor width and any render at a different width comes back as silence with
a success status — a valid-looking WAV of zeros, no error.

If you add a command that hosts a plugin at a caller-chosen width, plumb the widths through the
same way `cmd_audio_render.cpp` does, and sanity-check the AU slot's
`initialized with N channels` log against the width you asked for.
## A caller and its definition must share an archive, or Apple `ld` drops it

Apple's linker scans a static archive **once**. A member that becomes newly
needed *after* the scan has passed it is not revisited, so the CLI can fail with
an undefined symbol even though every object that defines it was built. The CLI
therefore force-loads its own implementation archives on Apple —
`pulp-view-core`, `pulp-view-script`, `pulp-canvas`, `pulp-runtime`,
`pulp-inspect-protocol` — in `tools/cli/CMakeLists.txt`, guarded by `if(APPLE)`
and `if(TARGET ...)` so plugin consumers are unaffected.

Force-loading only helps if the definition is actually *in* the archive being
force-loaded. The sharper rule is about placement: **when a TU compiled into
archive A calls a symbol, the definition belongs in A**, not in a sibling target
the CLI does not link. `session.cpp` is compiled into `pulp-inspect-protocol`
and calls `InspectorMainThreadRpc::call` in every configuration, while
`main_thread_rpc.cpp` sat in `pulp-inspect-runtime`; with the inspector enabled
— the default — the CLI linked the protocol archive, never the runtime one, and
the symbol had no definition to find. Adding the TU to the protocol archive only
under `if(NOT PULP_ENABLE_INSPECTOR)` fixes the stripped build and leaves the
default one broken. Put it in unconditionally and remove it from the other
target, so the symbol is defined exactly once rather than duplicated across two
archives that link together.

Two traps when verifying a link repair:

- **Read the build's own status, not a wrapper's.** A backgrounded
  `governed-build.sh … > log` reports the *wrapper's* exit; the build's result is
  whatever you echoed into the log. `BUILD_RC=2` with a trailing
  `[exited with code 0]` is a failed build, and `ls` on the expected binary is
  the independent check.
- **`governed-build.sh` blames host contention generically.** Its verdict
  ("pinned at the parallelism floor … this signature has passed on re-run with no
  code change") is about flaky *timing*. An undefined symbol is deterministic:
  re-running on a quiet host reproduces it exactly, so do not spend another full
  build on that advice.

Prove the repair with `nm -C` rather than a successful exit: the symbol should
appear as `T` (defined) with **zero** `U` entries, and the binary should run —
`pulp-cpp version` and `pulp-cpp sdk` are the cheapest live checks. Note the
argument form: it is `pulp-cpp version`, not `pulp-cpp pulp version`, and
`pulp-cpp sdk` rather than `sdk --help`.

### Never probe a pid with `os.kill(pid, 0)` on Windows

On Windows `os.kill(pid, 0)` is `os.kill(pid, signal.CTRL_C_EVENT)`: Python calls
`GenerateConsoleCtrlEvent`, which sends Ctrl+C to every process on the console
instead of testing `pid`. A liveness probe in a ctest-run script killed the whole
Windows ctest run that way (`0xC000013A`, "Terminate batch job (Y/N)?"). Every
probe goes through `tools/scripts/process_liveness.pid_alive`, which on Windows
opens the process with `PROCESS_QUERY_LIMITED_INFORMATION` and reads
`STILL_ACTIVE`; `tools/scripts/raw_pid_probe_lint.py` (in `gates.sh` and
`version-skill-check`) rejects a raw `os.kill(<pid>, 0)` anywhere in `tools/` or
`test/`. The one exception is `gpu_first_visible_a3_role_producer.py`, which is
copied as a single sealed file into evidence and so keeps its own Windows route
with a lint skip.

## Browser capture runtime dependency closure

When `tools/import-design/browser_capture/capture.mjs` gains a relative `.mjs`
import, add that module to `runtime_manifest.txt`,
`tools/cli/upgrade_install.hpp`, and the release product matrix together. Run
the upgrade runtime graph test so staged installs fail before shipping with an
unresolved module.

## Untrusted paths go through `pulp::runtime::is_safe_relative_path`

An archive entry, manifest member, template path or registry location that the
CLI joins onto a directory must be screened by
`pulp::runtime::is_safe_relative_path` (`pulp/runtime/safe_relative_path.hpp`),
never by `is_absolute()`: on Windows `/x`, `\x` and `C:x` are not absolute and
replace the destination's root when joined. Where a destination exists, also
check `pulp::runtime::is_within_directory` after the join.
`tools/scripts/safe_path_guard_lint.py` fails a `*safe*` guard that skips the
helper. A source-compiled test target that does not link `pulp::runtime`
(`pulp-test-cli-import-emit`, the gpu-probe model library) needs
`core/runtime/include` on its include path for the header.


## UI build and lint command changes

When changing `tools/cli/cmd_ui.cpp`, update this skill with the user-facing
command contract and run the paired UI build and clean-output lint tests. Keep
the CLI dispatch, Rust/C++ help summaries, command documentation, and the
clean-output manifest-role rules synchronized. A generated or vendor fixture
must be hash-verified even when it is excluded from authored-source linting.

## SDK profiles compile the shell exec JS bridge out

Every SDK configure the CLI emits compiles the bridge out through an explicit
`-DPULP_DEV_BRIDGE_EXEC=OFF`: `cli_sdk.cpp` (the from-source checkout SDK) and
`local_sdk_profile.cpp` (forge-dev and trace profiles) are all dev-profile
developer SDKs, so none of them can lean on `-DPULP_PROFILE=release` for it.
Tests OFF already implies it, but the flag is explicit in the local profile
because `validate_staged_install` asserts the cache key is PRESENT and off: a
missing key means a source tree that predates the option and compiled the
`/bin/sh` bridge in unconditionally, so absence is not safety. The profile
provenance records `features.bridge_exec: false`, and adding a feature key
changes that exact text, which is why `kForgeProfileRevision` and
`kTraceProfileRevision` moved with it — a prefix built under the old contract
keeps its own fingerprint. Bump the revision again whenever the feature object
changes; never edit an installed `sdk-provenance.json` to match.

## SDK configures name their `PULP_PROFILE`

`pulp sdk install` (`cli_sdk.cpp`, `ensure_checkout_sdk`) configures the
from-source checkout SDK with `-DPULP_PROFILE=dev`, and that is a decision,
not an oversight: it is a developer SDK, and the dev profile keeps hot reload
and the dev bridge working for a project built against it. It still passes
the stripped set explicitly (`PULP_BUILD_TESTS`, `PULP_BUILD_EXAMPLES`,
`PULP_ENABLE_AUDIO_PROBES` and `PULP_DEV_BRIDGE_EXEC` OFF) beside its
site-specific `PULP_ENABLE_INSPECTOR=OFF`, `PULP_ENABLE_DESIGN_IMPORT=OFF` and
`PULP_ENABLE_GPU=OFF`, and its source-install stamp records
`build_profile: dev`. `pulp-test-cli-local-sdk-profile` reads that configure
out of `cli_sdk.cpp` and fails if the profile flips to `release`, so do not
"harden" it; a release SDK comes only from `release-cli.yml`. The
forge-dev and trace profiles are development SDKs (design import and the GPU
stay on, never distributable), so `configure_arguments` passes
`-DPULP_PROFILE=dev` explicitly and `serialize_provenance` records
`build_profile: "dev"`; `validate_staged_install` requires the cache to say
exactly that (missing = a source tree older than the profile; `release` = a
different SDK). That key is part of the exact provenance text, so it moved
`kForgeProfileRevision` to 4 and `kTraceProfileRevision` to 3. Do not switch
the local profiles to `release` to "harden" them: the release profile would
seed `PULP_BUILD_EXAMPLES` and friends OFF (fine) but their provenance and
validator contract is `dev`, and a traced SDK can never be a release build.

## Advisory lane dispatch

The `pulp pr` wrapper invokes `tools/scripts/dispatch_advisory_lanes.sh` only
after a successful delegated Shipyard arm/ship path, and deliberately skips
`--no-arm`. Keep this hook after arming so advisory workflow dispatches bind to
the approved head; direct `shipyard pr` remains an interim gap until Shipyard
provides a native arm hook.

## `pulp ship package` ships stripped copies; its shell-out tests need the test cwd

`pulp ship package` stages a copy of each AU/VST3/CLAP bundle outside the
build tree, writes a dSYM of the unstripped executable to
`artifacts/symbols/`, strips local symbols from the copy's main executable and
re-signs it (`tools/cli/ship_bundle_strip.cpp`); the build output is never
modified. A new
package option that edits a bundle must work on that staged copy, before the
copy is signed, never on the build output. `test_cli_ship_shellout.cpp` finds
the CLI relative to its working directory (`../tools/cli/pulp-cpp`), so run the
binary from `build/test` (ctest does). From the repo root every ship case
SKIPs and the run still exits 0, which looks like a pass.

### A ship-time guard runs on the artifact, with evidence from the cache

`pulp ship sign|package|check` run the release-artifact forbidden-marker scan
(`tools/cli/ship_artifact_scan_guard.hpp` + `enforce_release_artifact_scan` in
`cmd_ship.cpp`) over the native binaries of the bundles they select. Two
rules when touching it:

- The gates are **derived from `CMakeCache.txt` and the SDK's
  `sdk-provenance.json`**, never passed by the caller, so a guard cannot be
  talked into a weaker gate set; keep `release_scan_gates_from_cache` in step
  with `pulp_release_artifact_active_gates` in
  `tools/cmake/PulpReleaseArtifactScan.cmake` (same precedence rules).
  `release_scan_gates` also enforces shipping policy. A development
  profile may record `PULP_RELOAD_DEV_WATCHER=1` with `PULP_DEV_BUILD=OFF`.
  The CLI still checks `reload-ship` in that case. Exercise both a clean
  bundle and a planted watcher marker with the `ship check` shellout test.
- A guard that does not apply (no scanner, no gate, no cache, a Windows
  host) **says so and proceeds**; one that ran and found a marker **refuses**
  as `forbidden-marker`; one that ran and could not reach a verdict (a
  symlink or `;` in a path, a runner that failed to start, the scanner's own
  FATAL) **refuses as `scan-error`**, never as a hit. `--skip-artifact-scan`
  is the only override, and it prints a warning on stderr every time. A new
  platform joins the scan by flipping `release_scan_supported()` once its
  runner and `nm` are proven, not by removing the skip. New ship
  stages that vouch for bytes call the same function with the artifacts they
  selected, after product filtering, never the whole build dir (test binaries
  legitimately carry every marker).

# G-7 graph probe parity

The `pulp graph probe` command and MCP `pulp_graph` tool expose bounded audio,
control, and event edge observations. Keep their `edge_kind` and
`destination_param` schemas aligned when changing graph probe diagnostics.

### SignalGraph notation tools

For `graph render --stems`, the CLI stages every stereo WAV beside the final
destination and publishes with hard links that refuse replacement. A late
collision can leave some names published, and a competing writer may replace
one afterward. Keep text and JSON errors explicit about the paths linked before
failure and the failed destination; only exit 0 confirms a complete set. The
destination filesystem must support hard links. Exercise a late mix collision
through the test-only interleaving and keep the other writer's mix intact.

`graph catalog` needs no file. `.pat` inputs use the public graph-patch parser;
`validate` and `fmt --notation` use strict saved-edge validation. Keep diagnostic
fields and codes identical across the public C++ API, CLI and MCP. Application
Processor registrations belong to the C++ catalog, not the default tool catalog.

Graph and notation load failures print `graph_patch_code_name` verbatim (`Ok`,
`InvalidDocument`, `FileUnreadable`, ...); never rewrite a code in
`tools/cli/cmd_graph*.cpp` (an earlier `invalid_graph` rewrite made the CLI disagree with
the C++ API). New CLI-only codes go in the `docs/reference/cli.md` table, and a
new C++ code needs a row in `test/test_cli_graph_code_parity.cpp`, the code list
in `docs/status/cli-commands.yaml` and, when MCP must agree, a fixture in
`test/test_graph_patch_tools.py` (which only runs inside the installed-SDK
ctest `cmake-graph-patch-sdk-consumer`; that ctest needs a full build and a
clean committed tree). `# flow 2` documents need no CLI change: `fmt` prints
whatever header the formatter chose, so assert the CLI text equals
`format_graph_patch` rather than hard-coding `# flow 1`.

### Transactional graph-file development reload

The C++ dev/loop delegate accepts `--graph-file` with an existing enrolled
`--graph-instance`, consent `--graph-grant` and `--graph-generation`. Reuse
`SignalGraphControlAuthority`, the product catalog, strict shared parser and
prepared-edit publication; no extension-only watcher or direct executor bypass.
The serialized control request stays bounded at 512 KiB. See
`docs/guides/graph-file-reload.md` for limitations and numeric installed proof.

A bounded watch must own and join its exact launched process group on return.
Name-based `pkill` can kill another session and leaves child ownership ambiguous.
Test readiness-to-return time as well as PID exit: a leaked sleeper can otherwise
exit naturally while inherited pipes keep the test waiting, producing false proof.

## Standalone drains Program Change from the idle loop

`StandaloneApp` creates a preset library and router when the processor sets
`supports_program_change` (`init_program_change`, called from `start()`). The
render callback only latches a request; `service_program_changes()` loads it on
the main thread. Both built-in editors call it beside `service_state_persistence`
from their idle hook. A standalone built without an editor must call it itself,
or a Program Change is latched and never applied.

## `pulp sdk install --local` validates `pulp.lock` first

`local_sdk_install.cpp` runs `tools/deps/pulp_lock.py` from the source snapshot
before building and refuses the install when the lock is missing or malformed.
A snapshot without `tools/deps/pulp_lock.py` is treated as a failure, not
skipped.

## The GPU adapter probe is Vellum's

Pulp no longer builds its own adapter probe. Vellum ships
`vellum-gpu-adapter-probe` in the SDK's `bin/` in SDK releases that provide it, and
`vellum diagnose-gpu` runs it for `pulp doctor gpu` in the Vellum mode, so
rendering health has one owner. In a configure with `PULP_ENABLE_PULP_VELLUM`,
`PULP_BUILD_TESTS` and Catch2 (the only one that adds the bridge's tests),
`integrations/pulp-vellum/tests` registers the SDK's binary as the
`vellum-sdk-gpu-adapter-probe` ctests: a pass with exit 0, and a fail with
exit 1 under `--simulate-empty-adapter`. `run_adapter_probe.cmake` checks the
exit status and parses the one JSON result exactly: schema, verdict, reason,
and the swatch counts as numbers, with a pass needing all three swatches checked
and none mismatched. CMake's JSON reader stops after the first value and keeps
the last of two equal keys, so the line is also parsed as the sole element of an
array and every key must occur once. `PASS_REGULAR_EXPRESSION` alone ignored the
exit status and matched substrings. In that same configure, an SDK new enough
to require the probe but without it fails configure (`PulpVellumAdapterProbe.cmake`, called
from `tests/adapter_probe_tests.cmake`); a configure without tests never runs
the guard. `pulp-vellum-adapter-probe-configure` (registered only for an SDK
new enough to require the probe) configures the whole project against the found
SDK staged intact, with only its probe left out, and restated as an older
version without the probe (which must configure and register no probe test), so
dropping the call or the include fails it, and
`pulp-vellum-adapter-probe-result-parser` feeds the parser malformed output.
Exit 4 from
diagnose-gpu only means the capability was unavailable: the selected Vellum
(`PULP_VELLUM_CLI`) may be older than the probe, so doctor gpu says the
check is unavailable and leaves the reason to Vellum's report, never claiming
the probe ran.

## `pulp audio` image PNGs are encoded without the render layer

`tools/cli/audio_png_encoder.cpp` writes the scope, waveform and spectrogram
PNGs from a raw RGBA buffer over the runtime's `zlib_compress`; `cmd_audio.cpp`
includes no `pulp/render` header. Keep it that way: a new image verb hands its
pixels to `encode_png_rgba` and never reaches for a surface. The unit test
parses the bytes by hand (CRCs, IHDR, inflate, filter bytes), so an encoder
change that a viewer would forgive still fails there.

## `pulp design record` and `lint-adherence` never read a failure as empty

Both verbs read their input through `read_text_file_checked` (`tools/cli/design_file_io.hpp`), which fails for a non-regular file, an unreadable file or a stream error. The older `read_text_file` returns an empty string on any failure, so using it there makes an unreadable file lint clean, or lets `record` rewrite a ledger it could not read. The ledger must also be one whole JSON object whose assets all carry a non-empty `name` (`ledger_json_is_intact`), because `parse_ledger` drops anything else and the next write would lose it. `--reconcile` aborts when an asset path cannot be inspected rather than treating the error as "missing". Files are written through `write_text_file_atomic`, which creates a uniquely named temp file exclusively, so do not reintroduce a fixed `<file>.tmp` sibling.

## Commit IDs are 40 or 64 hex

`gpu_health_run_attestation.py`, `verify_gpu_health_run_attestation.py` and the GPU first-visible A3 scripts accept a full lowercase commit ID of 40 hex (SHA-1) or 64 hex (SHA-256), never 41 to 63.

## `pulp create` initializes standalone projects as SHA-256 Git repositories

`pulp create` runs `git init --object-format=sha256` and makes one initial commit for a standalone project, unless `--no-git` is given or the project lands inside an existing work tree (`--object-format sha1` opts back to SHA-1 and needs no Git 2.29 gate). The initial commit disables signing, hooks and `core.hooksPath` so a user's Git config cannot break a scaffold. In-tree examples never get a repository. Keep the shell-out coverage in `test_cli_create_shellout.cpp` in step with any change here, and note that a GitHub remote for such a project must itself be created with `hash_algorithm=sha256`.

## `pulp sdk available` walks every release page, so filter in `sdk_release_list.hpp`

The repository publishes non-SDK prereleases (`artifact/<name>/<sha>`) alongside `vX.Y.Z` releases, and they sort between SDK versions. `pulp sdk available` therefore follows the `Link: rel="next"` chain (same origin only, `kMaxPages` pages of 100), skips drafts, prereleases and any tag that is not exactly `vX.Y.Z`, and prints a truncation line when the cap cut the list. Page walking, filtering and the cap live in `tools/cli/sdk_release_list.hpp` behind an injected fetcher; extend `test_cli_sdk_release_list.cpp` with a fake API rather than touching the network.

## A forced importer reinstall moves the old install aside first

`install_importer` renames the existing `tools/<id>/<version>` directory to `<version>.previous` before extracting, and restores it on every failure after that point (refused archive, missing skill source, skill or record write error); only a fully successful install deletes the `.previous` copy. A new failure path added after the extraction step must call `restore_previous()` before returning, or a failed `--force` leaves an empty install directory. The skill file is not rolled back if the record write is the step that fails.


## AAX scaffold substitution

When pulp create emits an AAX entry point, keep the AAX_ENTRY substitution in both the template verifier's known-variable set and cmd_create.cpp's substitution map. The Vellum choice is resolved per platform and should not leave an unresolved template token in generated projects.
