---
name: content
description: Validate, install, update, list, rescan, remove, and reveal data-only Pulp content packs for installed plugins. Use for presets, themes, samples, sample banks, wavetables, and other end-user data that must be reviewed before install or update.
requires:
  scripts:
    - tools/kits/pulp-package.schema.json
    - tools/kits/pulp-plugin-runtime.schema.json
---

# Pulp Content

Use this skill when a user has a `.pulpcontent` archive or local `content-pack` directory for an installed plugin.

Content packs are valuable because:

- plugin authors ship presets, themes, samples, sample banks, and wavetables without custom installers;
- users get validation, a visible target plugin/content path, and reversible removal;
- runtime plugins consume installed data through `ContentRegistry` or `PresetManager` content capabilities.

## Trust Boundary

For a model in a content pack, use its byte digest to match a `pulp gpu sessions --json` record. Keep the installed path and file name out of the session metadata.

`pulp add <name>` is for curated developer dependency packages.

`pulp kit ...` is for developer artifacts that may transform a project. Its `verify --execute-screenshots` has no renderer where the UI comes from Vellum and reports `capability-unavailable` per screenshot profile (see the `kits` skill, which also says where a build tree finds the Vellum CLI, and why one on `PATH` counts only at `pulp.lock`'s version).

`pulp content ...` is for end-user data installed into a plugin-specific content directory.

`pulp graph render --stems --output MIX.wav` writes local WAV files at the
selected paths. It does not install a content pack, even when those paths are
inside a project. Use the content validation and install steps only for an
actual pack.

Trust rules:

- content commands use no `pulp control` session, so none of the control operations a Vellum UI lacks (`docs/reference/capability-control.md`) affects them;
- content commands copy data only; they never run package CMake, JavaScript, scripts, dynamic libraries, or network fetches;
- `.pulpcontent` archives must include `files.sha256.json`, and every payload file must be listed and hash-matched before preview/install/update;
- update uses an explicit local path, not registry resolution, and rolls back a replaced version on failure;
- install/update/remove/reveal require safe single-component plugin/package/version ids;
- rescan is metadata-only and records `plugin_id` plus `manifest_sha256`;
- removal deletes only the installed pack root; user edits stay in the plugin's normal user preset path. The OK line names the deleted pack path — `Removed content pack <id> for <plugin> (removed <path>)` — for parity with `tool uninstall`.

Built plugins should embed `pulp.plugin-runtime.json` via `pulp_add_plugin(... CONTENT_CAPABILITIES ... CONTENT_KINDS ...)`. Agents and in-app installers should preview with that manifest before approval, then install with `approved=true`. Validate built bundles with `ValidationHarness::validate_plugin_runtime_manifest(...)`.

For generic bundled-audio banks, use capability `content.sample-banks.v1`,
kind `sample-banks`, and `exports.sampleBanks`. Bank manifests use
`pulp.sample-bank.v1`; their audio paths are relative to the content-pack root
and their lowercase SHA-256 hashes are verified before decode. Preserve future
edit, analysis, and playback metadata under namespaced `extensions` keys.

A failed release check can mean a tool is missing or cannot load its runtime.
Keep the sample and project pin unchanged. Use the complete archive for this
platform and verify the installed tools before rerunning the measurement.

On Windows, close Pulp tools before replacing them with `install.ps1`.
If recovery stops, keep `.pulp-install`. Leave the verified content pack
untouched and check the CLI files before retrying the measurement.

If the shell selects another command, use the installer's quoted path
to recheck the same sample before editing the pack. In PowerShell keep
the `&` before the path.

To check a verified sample offline, run `pulp audio validate doctor sample.wav --loudness --json`.
On exit 2, read `reason` and check `availability` for each value. A short sample can have
integrated loudness even when its loudness range is unavailable. If the reason
names a version mismatch, run `pulp doctor --versions --json`. Check for a newer
release with `pulp upgrade --check-only`. If it meets the project's version
requirements, install that release with `pulp upgrade --install --to X.Y.Z`.
Restart MCP and retry the same sample.
For an offline check, a current `pulp-cpp upgrade --check-only --json`
reports cached data. An empty cache tells you nothing about newer releases.

Sampler Heritage profile JSON is not a content pack: validate, canonicalize,
inspect, and render it with `pulp audio heritage ...`. Use `pulp content` only
when a profile and its assets are deliberately packaged as data for an
installed plugin; the Heritage CLI itself neither installs files nor targets a
plugin content root.

## Commands

```bash
./build/pulp content validate <path> --json
./build/pulp content preview <path> --plugin-runtime <manifest> --json
./build/pulp content install <path> --plugin <plugin-id> --yes
./build/pulp content update <path> --plugin <plugin-id> --yes
./build/pulp content list --plugin <plugin-id> --json
./build/pulp content rescan --json
./build/pulp content reveal <package-id> --plugin <plugin-id> --version <version>
./build/pulp content remove <package-id> --plugin <plugin-id> --version <version> --yes
```

Use `--root <dir>` only for tests, CI, or explicit sandboxing. Normal installs use the platform user-data root.

The `pulp content` command reference lives in the `content` section of
`docs/reference/cli.md` and the `content` entry of `docs/status/cli-commands.yaml`.
When you change a content subcommand or flag, update both and run `tools/check-docs.sh`.

## Agent Workflow

For a WAV from a content pack, run `pulp audio validate list` to choose
an offline check. A measurement cannot establish pack provenance.

1. Validate the pack.
2. Preview against the trusted plugin runtime manifest when available, and explain content id, version, capabilities, target plugin, supported kinds, and reload/restart policy.
3. Preview the install root using `reveal` or the install plan text.
4. Install or update only after explicit approval with `--yes`.
5. Use `rescan` when the index is missing/stale or after manual repair.
6. Remove only after explicit approval with `--yes`.
7. Never delete user-created presets or files outside the installed pack root.

Use MCP tools when available:

- `pulp_content_validate`
- `pulp_content_preview`
- `pulp_content_install`
- `pulp_content_update`
- `pulp_content_list`
- `pulp_content_rescan`
- `pulp_content_remove`
- `pulp_content_reveal`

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
a project. That write does not install a content pack or change project
configuration. Use the content validation and install steps above when handling
an actual pack.

## Archive entry names are screened portably

Content-pack archive entries pass through `pulp::runtime::is_safe_relative_path`
before extraction and `path_within` after the join. The helper refuses rooted
forms (`/x`, `\x`, `C:x`, `\\server\share`), `.`/`..`/empty components, and any
`\` or `:` inside a component on every OS, so a pack whose names would escape on
Windows is refused on macOS and Linux as well. A pack authored with backslash
separators or colons in file names therefore fails validation everywhere.

## A directory pack may not hold links

`pulp::state::copy_content_pack_files` (behind `pulp content install` /
`update` from a directory and `install_content_pack`) copies the manifest and
the declared exports only. Among those paths it refuses a symlink and a regular
file with more than one hard link before it writes anything: a hard link inside
the pack can name a file outside it, and no path check can tell the two apart.
The pack root is canonicalised once and opened without following a link, each
file is opened beneath it the same way, its type and link count are checked on
that descriptor, and the bytes are copied from it into an exclusively created
file. POSIX uses `openat` and keeps the permission bits (without setuid, setgid
or sticky). Windows starts at the drive or network share root. Parent directories
on the way to the pack open with traverse and attribute access. The pack itself
opens with read access. Windows opens each name with `NtCreateFile` relative to
its parent's handle and `OBJ_DONT_REPARSE`, which refuses symlinks and junctions
but still opens cloud and deduplicated files, and keeps the read-only attribute. Both
sides share `copy_pack_beneath`; never read a source by its path there. Hold only
the root's handle while others may rename it: Windows refuses to rename a
directory while a handle to something beneath it is open. Discovered file names must pass
`is_safe_relative_path`. A FIFO, socket or device anywhere in the scanned tree
(beneath a declared directory export, or as a declared export itself) refuses
the pack; only regular files and directories are content. Declared directory exports are
kept even when empty. `.pulpcontent` archives are unpacked by miniz, which
writes no links.

Install and update (CLI and `install_content_pack`) bind what they publish to
bytes only they can write. A `ContentStage` lives in
`Content/<plugin>/.pulp-content-staging` (created 0700; refused if it exists
with another owner or any group or other write bit), on the destination's
volume. An archive is snapshotted there through one descriptor before it is
validated; the snapshot is extracted once, into the stage, and its manifest and
sample banks are checked there, so every byte checked is a byte installed and
no shared directory (`$TMPDIR`) sits between a check and the install. Only
`validate` and `preview`, which install nothing, extract into a temporary
directory. A directory pack's manifest, declared exports and bank-referenced
audio are copied into the stage beneath its opened root, and validation (CLI)
and the compatibility decision and destination (runtime) read only that staged
copy.
Publication is one exclusive rename (a plain rename would replace an empty
directory). Every inventory reader skips entries named `.pulp-content-*`, and that
namespace alone is refused as a plugin, package or version id (other
dot-prefixed ids stay valid; the prefix is matched in any letter case, and
`packs_for_plugin` returns nothing for such an id). An install opens its input
once (`ContentSource`): the kind is decided by what was opened, a directory or
a regular file with an archive extension, and every later read goes through
that descriptor. A path swapped afterwards (a directory replaced by an archive,
or a pack root replaced by another) cannot change the kind or anything that is
read; the bytes installed are the ones the opened input held. A missing input,
or one that is neither a directory nor an archive, is refused from that
classification alone, without reading the pathname again. An archive with two
entries for one output path is refused, and so is any entry whose output path,
or a directory above it, differs only in ASCII case from one already taken
(`ArchiveOutputClaims`). A directory entry spelled with a trailing `/` is
refused as an unsafe path; one marked only by its directory attribute is
claimed the same way as a file, as are the directories a file implies, and it
is never extracted. Digests are checked by entry index the way
entries are extracted, and every file entry is created exclusively, so any
other folding a volume does is refused too. The CLI writes
`index.json` atomically (exclusive sibling, fsync, rename), and a successful
install reports the published paths, not the stage.

## Archives are size-budgeted from the central directory

A `.pulpcontent` archive declares each entry's decompressed size, so
`ContentSizeBudget` (`core/content/include/pulp/state/content_install_limits.hpp`)
admits the whole pack from metadata before anything is inflated: 4 GiB total,
1 GiB per entry and 65536 entries by default. `--max-pack-bytes <n>` on
`validate` / `install` / `update` lowers both byte caps through
`clamp_content_install_bytes`; it can never raise a default, which is what lets
the docs state the caps as ceilings. The entry-count cap is what bounds the hash
check's cross-reference of archived against declared files, so it is not a
knob. The runtime installer takes the same `ContentInstallLimits`. The budget runs
*before* the manifest is read and before the `files.sha256.json` hash check,
because both inflate entries onto the heap. A refusal
names the entry (`archive-size: entry ... above the per-entry cap`); miniz
enforces the declared size during extraction, so a stream that inflates past its
own header fails there rather than growing past the budget.

The header lives in `pulp-content`'s include directory even though its include
path is `pulp/state/...`: only content code uses it, and the owning directory,
not the prefix, decides which subsystem a header belongs to
(`tools/scripts/vellum_policy.json` lists `core/content/include` as content's).
Keep content-only headers there, never under `core/state/include`, or an
extracted state unit carries content policy it does not use.

## Design-import UI source snapshots stay out of content-pack extraction

The design-import `pulp ui build/check` surface emits and verifies an owned UI
source snapshot with a deterministic manifest. Keep its source/build contract
and clean-output validation in the UI/importer lane; do not route generated UI
source through content-pack extraction.

`pulp create` documentation shares `docs/reference/cli.md` with the content commands. Editing the create section there does not change the content-pack contract.

The `pulp design` section there names a UI for its configure. `content_commands.cpp` runs no configure, so content commands behave the same with either UI and need no such choice.

The audio-only rows in `docs/status/cli-commands.yaml` do not change content
pack validation, installation, or package ownership.
