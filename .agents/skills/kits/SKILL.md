---
name: kits
description: Search, inspect, plan, apply, remove, pack, and scaffold local Pulp package manifests. Use for Pulp-native source/UI/template kits and for untrusted or semi-trusted manifest-bearing artifacts that must be reviewed before project mutation.
requires:
  scripts:
    - tools/kits/pulp-package.schema.json
    - tools/kits/pulp-registry-manifest.schema.json
---

# Pulp Kits

Use this skill when a user has a local Pulp kit directory, `.pulpkit` archive, wants to create one, or asks whether an external manifest-bearing artifact is safe to compose into a project.

Kits are valuable because:

- developers share real Pulp source, UI, templates, validation fixtures, graph nodes, and native components instead of copy-pasted examples;
- users see capabilities, licenses, files, realtime/platform claims, and project changes before approval;
- agents inspect and plan from structured metadata without executing untrusted package code.

## Trust Boundary

Keep local GPU audio session logs out of kits. A kit can supply code that starts recording, but session records belong to the user who ran the plug-in.

`pulp add <name>` is for curated dependency packages from Pulp-controlled registry metadata.

`pulp kit ...` is for local or external Pulp-native artifacts that may transform a project, install files, or introduce executable source. The workflow is inspect, plan, verify, approve, apply.

`pulp graph render --stems --output MIX.wav` writes local WAV files at the
selected paths, including paths inside a project. It does not create or apply
a kit or change project configuration. Keep the inspect, plan and verify steps
for an actual kit.

Trust rules:

- metadata commands never run package CMake, JavaScript, scripts, dynamic libraries, remote search, or content installers;
- `.pulpkit` archives must include `files.sha256.json`, and every payload file must be listed and hash-matched before the manifest is trusted;
- apply requires explicit approval and writes only owned project files;
- remove uses `.pulp/kits.lock.json` ownership records and is constrained to `pulp-kits/<kit-id>/...` plus known generated lock/CMake files; because a kit removal spans a set of files, the OK line names the count it deleted — `Removed kit <id> (removed N files)` — rather than a single path, for parity with `tool uninstall`;
- packing and publish dry-run never execute package code.

The checks that stand between an untrusted archive entry and the filesystem live once in `tools/cli/cli_fs_util.hpp` (`pulp::cli::fsutil`) — `path_is_within`, `safe_archive_rel`, `is_package_archive_path`, `temporary_archive_root` — and are pinned by the `[fs-safety]` cases in `test/test_cli_kit_commands.cpp`. They are shared deliberately: while the kit family carried a private copy, that copy drifted away from the CLI's other one. Change them for every caller or not at all.

Two functions named `path_is_within` exist, and they are not interchangeable:

- `pulp::cli::fsutil::path_is_within` (`cli_fs_util.hpp`) is purely lexical. It `lexically_normal`-s both arguments and compares them component by component, and it never makes either one absolute.
- `pulp::cli::path_is_within` (`cli_common.hpp`) calls `fs::absolute` on both arguments first, resolving them against the process CWD.

`kit_commands.cpp` binds the `fsutil` one through a using-declaration at the top of its anonymous namespace. Because that file sits inside `namespace pulp::cli::kit`, deleting or moving the using-declaration silently re-binds every unqualified `path_is_within` call to the `pulp::cli` version: it still compiles, and the containment semantics change underneath the extraction guard. Qualify the call or keep the using-declaration.

The lexical choice makes two caller obligations load-bearing rather than implied:

- Both arguments must be in the same frame of reference. A relative path and an absolute path never share a prefix, so a mixed pair always returns false — a forgotten `fs::weakly_canonical` / `fs::absolute` on one side reads as "escape rejected" instead of failing loudly. Every kit call site resolves both sides itself before calling. Keep new call sites doing that rather than absolutizing inside the helper, which would hide the mistake instead of exposing it.
- Lexical normalization does not follow symlinks, so a link inside the root that points outside it still reads as within. Containment is not a symlink guard; `collect_pack_files` rejects symlinks in a package tree as its own separate check.

## Commands

```bash
./build/pulp kit validate <path>
./build/pulp kit search <query> --root <dir> --lane kit --json
./build/pulp kit search <query> --root <dir> --lane content --json
./build/pulp kit validate <path> --json
./build/pulp kit inspect <path> --json
./build/pulp kit plan <path> --project <dir> --json
./build/pulp kit verify <path> --project <dir> --json
./build/pulp kit verify <path> --project <dir> --execute-screenshots --json
./build/pulp kit apply <path> --project <dir> --yes
./build/pulp kit remove <kit-id> --project <dir> --yes
./build/pulp kit pack <path> --output <file> --json
./build/pulp kit publish <path> --dry-run --json
./build/pulp kit publish <path> --dry-run --registry-manifest <file> --json
./build/pulp kit init --kind source --id com.example.my-kit --dir ./my-kit
./build/pulp create "Kit Gain" --template ./my-template-kit --no-build --ci
```

Validation reads `pulp.package.json` plus declared local files only. It checks shape, licenses, Pulp/C++ requirements, known Pulp module dependencies, and declared evidence hashes before plan/apply. `content-pack` manifests can be searched, validated, and inspected, but `pulp kit plan/apply/publish` rejects them; switch to `pulp content ...`.

A sampler Heritage profile is also not a kit by itself. Use `pulp audio
heritage validate|canonicalize|inspect|render` for the versioned profile and
its evidence. Use the kit lane only when a reviewed package intentionally wraps
that data together with Pulp source, UI, templates, or project mutations.

Developer notes:

- `pulp kit search` is local discovery only; it never fetches and never makes a result trusted.
- `pulp kit publish --dry-run` is local registry-readiness only. Remote registry submission is disabled.
- Agent-authored packages need `authoring.humanReview.reviewed: true` before publish dry-run can pass.
- Template kits need `validation.generatedProjectDiffs` before `pulp create --template <kit-dir>`.
- `pulp create --template <kit-dir> --ui` accepts only `vellum` or `none`. `--ui vellum` also needs
  the kit's template directory to hold `view.hpp.template`, `view.cpp.template` and a
  `CMakeLists.txt.template` with `{{UI_LINE}}`; otherwise create refuses it as a script-UI template.
- UI kits need screenshot evidence when their SDK provides the Pulp renderer. Run `pulp kit verify` after plan review; use `--execute-screenshots` only when rendered artifacts are explicitly needed.
- In an SDK whose UI comes from Vellum there is no `pulp-screenshot`: each screenshot profile fails with `capability-unavailable`, naming `vellum screenshot --bundle <prepared Vellum authoring bundle>` for an unsized capture and vellum#946 for sized capture. Prepare the exported `pulpUiScripts` entrypoint as a Vellum authoring bundle before invoking that command; Vellum renders a bundle only at its own size, so a profile's size and baseline cannot be forwarded yet. Report this typed refusal when no render artifacts are produced. In a build tree, the Vellum SDK that has that CLI is the directory named in `build/tools/cli/vellum-sdk-root`; run `python3 <dir>/vellum_cli.py` with `VELLUM_SDK_ROOT=<dir>` when no `vellum` is on `PATH`.
- Do not replace a missing kit screenshot with `pulp control call ... dev.pulp.ui/capture@1` in such an SDK: its Standalone does not serve live-editor capture yet either (`docs/reference/capability-control.md`).
- Run a `vellum ...` command that a kit report names with the Vellum this Pulp uses. An older `vellum` on PATH may lack the command. `pulp` itself runs the one on PATH only when it is the version in `pulp.lock` (see `docs/reference/cli.md`, "Finding the Vellum CLI").
- For the Pulp renderer path, `--execute-screenshots` runs the screenshot tool via `pulp::platform::exec` (argv vector, no shell) in `maybe_execute_screenshot_profile`. Keep it off `std::system`: on Windows a `cmd /c` command that starts with a quoted tool path plus further quotes mis-parses and never launches the tool. See the `exec`-vs-`std::system` gotcha in the `cli-maintenance` skill.
- After applying a UI kit, recommend `pulp_use_kit_ui(...)` only when the developer chooses to attach the reviewed script/tokens/assets.
- Graph/native kits must surface exported fixtures/files, platform claims, and realtime claims before apply. Verification must not load dynamic libraries.
- Compare two existing WAV fixtures without running kit code using
  `pulp audio validate compare reference.wav candidate.wav --mode null --tolerance -60 --json`.
  Exit 1 means the peak difference exceeded the example limit of −60 dBFS.
  Exit 2 means the comparison was unavailable. For `version-mismatch`, run
  `pulp doctor --versions --json` before drawing conclusions about the kit.
  If a CLI archive fails its version check, keep the kit's SDK pin and
  retry the installation with the complete release for this platform.
  Check for a newer CLI release with `pulp upgrade --check-only`. Install it
  with `pulp upgrade --install --to X.Y.Z` if it meets the kit's project pins.
  A current `pulp-cpp upgrade --check-only --json` reads local data only.
  If the launcher cannot start, use the installer for that directory.
- If another upgrade holds `.pulp-upgrade.lock`, wait for it to finish.
  If it stopped, keep the backups and inspect the installation before
  removing only an empty lock directory. Leave the kit and its SDK pin intact.
- If the shell selects another command, rerun the comparison using the
  installer's absolute path. In PowerShell check `Get-Command pulp -All`.
  Check the client's MCP selection separately.
- On Windows, close Pulp tools before reinstalling. Preserve `.pulp-install`
  if recovery stops. Start MCP again after the repair and compare the same
  kit fixtures before changing project settings.
- Signed `node-pack` kits must not claim iOS/AUv3 support.

## Agent Workflow

To check a captured kit example, use `pulp audio validate list` to find
WAV checks without loading the kit or starting a host.

1. Search only local roots with `pulp kit search` when discovery is needed; do not treat results like curated `pulp add` packages.
2. Validate or inspect the kit. If the result is `lane: content` or `kind: content-pack`, switch to the `pulp content` workflow before preview/install.
3. Explain capabilities, licenses, dependency package ids, paths, and validation issues.
4. Make the trust boundary explicit: curated dependencies use `pulp add`; project-transforming artifacts use `pulp kit`.
5. For a template kit creating a new project, run `pulp create "<name>" --template <kit-dir> --no-build --ci` after validation. Use a real build without `--no-build` when you need proof that exported format targets compile; generated tests may be skipped if the standalone SDK/project does not provide Catch2.
6. If existing-project mutation is requested, run `pulp kit plan <path> --project <dir> --json` and present the actions.
7. Run `pulp kit verify <path> --project <dir> --json` when declared validation profiles should be evaluated after plan review; add `--execute-screenshots` only when the reviewed plan should also produce Pulp-rendered screenshot artifacts.
8. Apply only after explicit approval, using `pulp kit apply <path> --project <dir> --yes`.
9. Remove only after explicit approval, using `pulp kit remove <kit-id> --project <dir> --yes`.
10. Pack archives with `pulp kit pack <path> --output <file> --json` when distribution is requested.
11. Run `pulp kit publish <path> --dry-run --json` before recommending registry submission; include `--registry-manifest <file>` when signed registry metadata is available.
12. For UI kits, surface declared screenshot profiles and reports as evidence before recommending apply; if `--execute-screenshots` was used, include the generated artifact paths, render logs, visual diff reports, and any declared tolerance.
13. For graph/native kits, surface exported graph/state fixtures, node-pack manifests, native component files, platform claims, and realtime claims before recommending apply.
14. Do not run package CMake, JavaScript, scripts, dynamic libraries, or network fetches during search/validate/plan/apply/remove/pack/create-from-template/publish-dry-run.

Use MCP tools when available:

- `pulp_kit_validate`
- `pulp_kit_search`
- `pulp_kit_inspect`
- `pulp_kit_plan`
- `pulp_kit_verify`
- `pulp_kit_apply`
- `pulp_kit_remove`
- `pulp_kit_pack`
- `pulp_kit_publish_check`
- `pulp_kit_init`

## Related extend surfaces

`packages`, `kits`, `content`, and `installable-tools` are Pulp's four ways to
extend a project or machine, and they share one lifecycle contract: **add is
validated, remove is confirmed + confined to the surface's own area + names what
it deleted, and both add and remove ship tests.** Pick the right surface and read
the shared contract in
[extending-pulp.md](../../../docs/reference/extending-pulp.md).

- [`packages`](../packages/SKILL.md) — third-party audio DSP libraries → a project
- [`kits`](../kits/SKILL.md) — reusable Pulp code/UI/templates → a project
- [`content`](../content/SKILL.md) — data-only packs (presets/samples) → an installed plugin
- [`installable-tools`](../installable-tools/SKILL.md) — machine-level dev/agent tooling under `~/.pulp/tools/`, plus the shared validate-and-uninstall-from-outside-a-checkout bar

`pulp music drum hit` writes a WAV at its selected `-o` path, which may be inside
a project. That write does not create or apply a kit or change project
configuration. Keep the plan, verify and approval steps above for actual kit
changes.

## Sample-bank schemas live here, but banks are content, not kits

`tools/kits/pulp-sample-bank.schema.json` describes `pulp.sample-bank.v1`, and
`pulp-package.schema.json` carries the matching `exports.sampleBanks` array.
The schema mirrors the C++ contract in `pulp/audio/sample_bank.hpp`: its
`maxItems` bounds (4096 samples, 65536 zones) must stay equal to
`kSampleBankMaxSamples` / `kSampleBankMaxZones`. A schema that permits more than
the parser accepts turns a validation error into a confusing runtime
`resource_limit_exceeded`.

**`pulp kit apply` deliberately refuses content packs.** A manifest declaring a
content-pack kind fails with `content-pack-wrong-lane` and points at
`pulp content validate` / `preview` / `install`. Kits mutate a project; content
packs install data for an already-installed plugin, and they must keep separate
trust and confirmation paths. Do not "fix" that refusal by teaching `kit apply`
to install content.

## Design-import UI source snapshots stay out of kit installation

The design-import `pulp ui build/check` command emits and verifies an owned UI
source snapshot with a deterministic manifest. It is a source/build contract,
not a kit package; keep its output validation and clean-output lint separate
from kit installation and mutation.

`docs/reference/cli.md` also documents `pulp create`, which initializes the generated standalone project as a SHA-256 Git repository. That repository setup is unrelated to kit manifests or kit application.

The `pulp design` section there names a UI for its configure. `kit_commands.cpp` runs no configure: the CMake it writes takes the UI of the project that includes it, so never set `PULP_UI_FROM_VELLUM_IN_TREE` in a kit.

The audio-only rows in `docs/status/cli-commands.yaml` do not change kit
manifests, application, or project mutation.
