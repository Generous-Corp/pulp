---
name: upgrade
description: "Discover new Pulp CLI releases, review applicable migration notes for the version hop, and run `pulp upgrade --install` with user consent. Shells out to `pulp doctor --versions --json` and `pulp-cpp upgrade --notes --json` — no hardcoded paths."
allowed-tools:
  - Bash
  - Read
  - AskUserQuestion
---

Interactive upgrade assistant for the Pulp CLI. Reuses the `upgrade`
skill (`.agents/skills/upgrade/SKILL.md`) for authoritative guidance;
this file is the Claude Code surface that wires the pieces together.

## 1. Confirm `pulp` is on PATH

```bash
command -v pulp >/dev/null 2>&1 || {
  echo "pulp CLI not found on PATH."
  echo "Install with: curl -fsSL https://www.generouscorp.com/pulp/install.sh | sh"
  exit 1
}
```

Set `BIN` to the absolute directory of the intended installation after
resolving any symlinks. Use this directory for both executables, even if
PATH selects another installation. If the launcher is missing or cannot
start, rerun the installer before continuing.

Check for a nonempty `PULP_USE_CPP`, which can send even an absolute path
to C++. Confirm that the intended Rust launcher's `upgrade --help` shows
the `--install` flag and `.pulp-upgrade.lock`. If rollback is active or the launcher is
uncertain, use only `"$BIN/pulp" upgrade --check-only`, then stop. It can
return cached text. Preserve the override. An older native command can
install with `--json` alone. On current `pulp-cpp`, checks are cache-only
and a paired engine refuses `--install` with exit 2.

With the Rust launcher, use `--install --to X.Y.Z` to select a version.
A positional version or empty `--to` exits 2. You can add `--no-color`
before or after `upgrade`.

## 2. Pull version diagnostics (structured)

```bash
"$BIN/pulp" doctor --versions --json
```

Parse the JSON to extract:

- `cli.raw`                 — installed CLI semver (e.g. `"0.30.0"`)
- `plugin.raw`              — Claude plugin semver from `plugin_json_path`
- `plugin_json_path`        — absolute path to the plugin's `plugin.json`
- `project_sdk.raw`         — active project's SDK (if inside a Pulp project)
- `project_cli_min.raw`     — the active project's `cli_min_version` pin (if any)
- `findings[]`              — advisory skew messages

Save `cli.raw` as `OLD`. Use `"$BIN/pulp" upgrade --json` for a fresh check. Capture its `latest`
value as `LATEST`. The cache-aware `--check-only` can also query a release.
If `source` is `disabled` or `latest` is empty, report that no target was
resolved. Never substitute an unreviewed release.

## 3. Pull applicable migration notes

Use the native engine beside the selected launcher. Check its version
against the launcher first. If it is unavailable or mismatched, report the
gap. The Rust notes response has an empty entries array even for a release
with published changes.

```bash
"$BIN/pulp-cpp" upgrade --notes --json --from "$OLD" --to "$LATEST"
```

Expected JSON shape (stable surface — do NOT rename keys, they are
guaranteed by `test/test_cli_shellout.cpp [issue-548]`):

```json
{
  "from": "0.27.0",
  "to":   "0.30.0",
  "entries": [
    {
      "version":   "0.28.0",
      "breaking":  false,
      "summary":   "...",
      "applies_if":"cli_version_from < 0.28.0 && cli_version_to >= 0.28.0",
      "body":      "..."
    }
  ]
}
```

Entries whose `applies_if` didn't match the hop are filtered out by
the CLI; you only see what's relevant.

## 4. Present a compact version table

Render in the chat:

```
Pulp version status
-------------------
  CLI binary:   v<cli>  ->  v<latest>   (<upgrade-hop-or-"current">)
  Claude plugin: v<plugin>
  Project SDK:   v<project_sdk>   (at <project_root>)
  [skew]        <finding.message>    -- one line per advisory finding
```

Then the migration notes section. For each entry in `entries[]`:

```
-- v<version><BREAKING? " [breaking]">
   <summary>

<body>
```

An empty list means this index has no matching entries. The old engine
has only the notes embedded when it was built. Mark its report provisional
until the verified target engine has checked the same hop.

## 5. Offer an action menu via AskUserQuestion

Use AskUserQuestion with the relevant options below. Prefer the first
three when an active project is present; offer the registry-wide option
only when the user asked for all projects.

- **"Upgrade CLI + pin this project SDK"** — runs `pulp upgrade --install`,
  then proposes `pulp project pin` in the active project resolved by
  `doctor --versions`. This changes the project's pinned Pulp SDK,
  not the app/plugin product version.
- **"Upgrade CLI only"** — runs `pulp upgrade --install` only. No project changes.
- **"Pin this project SDK only"** — skips `pulp upgrade`; proposes
  `pulp project pin` inside the active project. Useful when the CLI is
  already current but `project_sdk.raw` is behind.
- **"Pin all registered project SDKs"** — only offer this when the
  user explicitly wants registry-wide changes; propose
  `pulp project pin --all --dry-run` first, then a real
  `pulp project pin --all` after review.
- **"Dismiss"** — no action. Remind the user they can re-run `/upgrade`
  or `pulp doctor --versions` at any time.

## 6. Run the chosen action

For a CLI install, pass the version the user selected. For example, after
approval of the latest release, use the same launcher as in step 2.

```bash
"$BIN/pulp" upgrade --install --to "${LATEST:?No selected release}"
"$BIN/pulp" doctor --versions --json
```

Stop on a failed upgrade. If a required tool failed verification, obtain
a complete release for this host before retrying. Run one updater at a
time. Check that the reported version matches the
requested one, then restart any running MCP server. SDK installation and
project pinning are separate actions. Before changing the project, verify
that the sibling `"$BIN/pulp-cpp" version` also reports the target release.
Use the previous and intended SDK versions for a project-only hop.

```bash
"$BIN/pulp-cpp" upgrade --notes --json --from "$OLD" --to "$LATEST"
```

Show any newly discovered breaking changes before changing the pin. The
Rust project command does not render these notes.

For "Pin project SDK" paths, do not execute the pin until the user
has seen the target project and target SDK version. Start with a dry
run unless the user already gave explicit permission:

```bash
"$BIN/pulp" project pin --to "$LATEST" --dry-run
"$BIN/pulp" project pin --to "$LATEST"
```

If the user wants the global CLI and the active project SDK moved in
one flow, use the verified release from the install step, recheck `"$BIN/pulp" doctor --versions`
and propose `pulp project pin --to <post-upgrade-cli-version>`. If
they are inside the Pulp source checkout, do not run `pulp project
pin`; that checkout uses the release/version workflow.

## 7. After-upgrade follow-up

Report the verified CLI and SDK versions, the selected project pin and
the migration notes from the destination release. If you could not verify
that index, name the gap.

If any of those notes are breaking and mention a symbol grep pattern,
offer to grep the user's project for it as the next turn. Don't
execute the grep eagerly — wait for explicit consent.

## References

- Skill: `.agents/skills/upgrade/SKILL.md` (full decision tree, common patterns, bypass trailers)
- CLI: `tools/cli/cmd_upgrade.cpp` (`--notes --json` output)
- Launcher upgrade logic in `experimental/pulp-rs/src/cmd/upgrade.rs`
