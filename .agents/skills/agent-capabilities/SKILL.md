---
name: agent-capabilities
description: Maintain Pulp's installed design-time agent capability manifest and public-surface ledger. Use when adding, removing, renaming, or materially changing public audio, MIDI, signal, timebase, or sequence APIs; registering a new algorithm for generators; changing capability support or deprecation state; or repairing agent-capabilities freshness, schema, fingerprint, tombstone, or installed-SDK tests.
---

# Agent Capabilities

## The counters are assigned at land

`MANIFEST_REVISION` and `SURFACE_INVENTORY_VERSION` are assigned by the
version-at-land bump, not by branches. A branch changes the registry, headers
and fingerprints, runs `--write`, and leaves both constants at the base value.
The regenerated snapshot is then **pending**: its material differs from the
last state `tools/agent-capabilities/contract-history.json` recorded, under the
same counter. `--check` accepts that, and the next SDK bump runs
`agent_capability_manifest.py --assign-pending`, which advances each pending
counter by one and regenerates inside the bump commit. A hand-picked counter
was a single integer every open branch raced for; one merge staled the rest.

- `--status` prints each counter as `assigned` or `pending` (JSON). A pending
  revision names no published contract; do not cite it as one.
- `--require-assigned` is the release guard: `auto-release.yml` withholds the
  SDK tag while a counter is pending.
- A branch that still hand-bumps a counter to base + 1 keeps working; the
  rule only stopped requiring it.
- A pending state is never appended to the history, so two materials never
  share a counter there.
- If the bump's assignment keeps failing (its log says `could not assign
  pending capability counters` or `timed out`), fix the cause and land
  `--assign-pending` by hand as an ordinary PR from `main`. The withheld SDK
  version is tagged by the next push only if `main` is still at it; once a
  later bump moves the version, it is skipped. See
  `docs/guides/release-watchdog.md`.

### A bump's assignment is only valid on the main it was cut from

`--assign-pending` assigns the material of the commit the bump PR was cut
from. Any later landing that changes capability material (a public header, a
capability record) leaves the bump naming a state `main` no longer has, and
every merge group that carries it fails `--check` with `records a state that
is neither the protected base's own state nor its version-at-land assignment`
and `surface inventory_version changed without a surface change`. Merging
`main` into the bump does not help; it has to be rebuilt. Two consequences
are wired in:

- `version_at_land.py` rebuilds a standing bump PR that carries a capability
  assignment as soon as a capability landing outgrows it, without waiting out
  `PULP_BUMP_COALESCE_MINUTES` (`_capability_assignment_is_stale`), and
  repairs such a head after an ejection or a red check even when
  `PULP_BUMP_HEAL_STALE_PR` is off, since it can never land. It still never
  pushes to a bump PR that is in the merge queue.
- A `merge_group` run judges the group against the protected branch tip
  (`merge_group.base_ref`), not `merge_group.base_sha`, which is the previous
  queue entry. Judged against its queue parent, a group behind a doomed bump
  validated only its own increment, went green, and the HEADGREEN queue
  landed the doomed bump with it. `main` then failed `--check` against its own
  parent and every capability-touching PR that merged `main` inherited the red
  until the next bump. The tip is used only when it is on the group's history
  and `base_sha` descends from it; otherwise `base_sha` is kept. Either way the
  run's stderr names the base it used (`merge group judged against ...`), so
  read that line first when a bump lands red.
- A pull request is judged against the first parent of the merge ref it
  checked out, not the event's `base.sha`, when that checkout is GitHub's merge
  of this PR's head, the event base is an ancestor of the parent, and the
  parent is on the live protected branch. The merge ref is rebuilt when `main`
  moves but the event keeps the older base, so a PR older than a version-at-land
  bump used to fail `entries[N] records a state that is neither ...` on a
  history entry it never wrote. Stderr says `pull request judged against its
  merge parent`; anything unproven keeps the event base.

The sections below that say "increase the counter" describe the hand-bump
flow that branches no longer need; leave the constants alone instead.

## The records are one file per entry

Three records that nearly every capability change touched are directories of
small files, each named after its own entry (`agent_capability_store.py`):

| Record | Layout | Written by |
|---|---|---|
| Surface ledger | `docs/status/agent-capability-surface/meta.json` (schema, roots, `inventory_version`), `headers/<include>.json`, `tombstones/<include>.json` | `--write` |
| Contract history | `tools/agent-capabilities/history/<entry digest>.json`, each naming its `parent` digest | `--write` / `--assign-pending` |
| Binding header fingerprints | `tools/agent-capabilities/fingerprints/<include>.json` | `--accept-fingerprint <include>` |

Two branches that touch different headers therefore touch different files and
git merges them; only two changes to the same header meet in one file, which is
the review signal. The single files they replaced
(`docs/status/agent-capability-surface.json`,
`tools/agent-capabilities/contract-history.json`) are refused by
`hotspot_edit_guard.py` and by `--check`, and a `header_fingerprint=` argument
added to a catalog row is refused the same way. Older paragraphs below that
name the single files describe the same records; the commands they give are
updated to the directories.

- **Readers see the same documents.** `store.load_surface(root)` /
  `store.load_history(root)` assemble the combined documents; at a revision use
  `store.text_at(root, rev, <single-file path>)` or `store.read_at(...)`, which
  read either layout, so a base older than the split still compares. Print one:
  `python3 tools/scripts/agent_capability_store.py show-history origin/main`.
- **A binding no longer carries its digest.** `binding(...)` takes no
  `header_fingerprint`; the reviewed SHA-256 lives once per header in its
  fingerprint fragment. After reviewing a changed header, record its digest
  with `python3 tools/scripts/agent_capability_manifest.py --accept-fingerprint
  pulp/<domain>/<header>.hpp`, then `--write`. A new binding header needs the
  same command once. `--write` never restamps a fingerprint, and drops the
  fragment of a header no binding names. `REVIEWED_HEADERS` rows in
  `agent_capability_registry.py` still carry their own `fingerprint` literal.
  A comment-only or formatting edit changes it too, so format the header first,
  update the literal, and then run `agent_capability_rederive.py`.
- **A changed header can still be in the frozen legacy baseline.** Then
  `--accept-fingerprint` answers that no capability binding names it. Review the
  header, add a `REVIEWED_HEADERS` row with the new digest and run `--write`.
  Leave its entry in `legacy-unreviewed-baseline.json` as it is.
- **Reviewed infrastructure headers carry a literal fingerprint.**
  When reviewing a change to an infrastructure header, update that literal and
  regenerate its header record. Cite the stable include path in exposure rows
  so ordinary header edits do not invalidate unrelated evidence.
  Sampler heritage execution and character-delay primitives use this review
  path. Changes to inline filtering still require reviewed fingerprints even
  when signatures stay the same. Keep their capability-key lists empty and
  regenerate only the affected surface records after the final header edits.
  The two CharacterDelay wet outputs share state. Use `process()` for
  tone on the first echo and `process_with_feedback_only_tone()` for
  tone on later repeats. Neither method adds a generator capability.
  The Forge catalog descriptor lists the controls a consumer can use.
  Regenerate the method inventory as well when a public method changes.
  When two branches change CharacterDelay, review the combined header and
  compute its fingerprint again. Neither parent digest describes both edits.
  Check the first echo with no warm-up, then change time after one silent
  sample to verify that live changes still glide. Run both the engine and
  catalog tests so the host's first parameter update is covered.
  The scalar lookup table uses this review path. Its prepared table is
  signal-processing infrastructure. When the public header changes,
  refresh its registry fingerprint and regenerate its header record.
  The host sample clock contract in `pulp/playback/transport.hpp` uses this
  review path. Its public fields describe runtime timing. The header record
  tracks those declarations for review without advertising a design capability.
  The clip-end ordering accessors in `pulp/playback/audio_renderer.hpp` are
  also infrastructure. Their flags are prepared with the immutable track and
  read by the audio renderer; they do not add an authoring capability. Review
  the header, update its registry literal and regenerate only its surface record.
  The loaded CLAP slot in `pulp/host/plugin_slot.hpp` also uses this path.
  Use `declares_no_audio_inputs()` to confirm that a loaded instance reports
  zero audio input ports. A zero in cached `PluginInfo::num_inputs` can
  also mean port metadata was unavailable.
  `pulp/audio/format_reader_source.hpp` tracks a runtime decoder adapter as
  infrastructure. A control-thread file snapshot covers the file channels.
  Extra output lanes are silent. Callback playback copies only from that
  snapshot, while decoding retains its allocation and locking costs off-thread.
  When this adapter changes, keep snapshot decoding outside callback lifecycle
  methods and make playback copy only from prepared samples. Refresh the
  registry fingerprint and surface record together with the implementation
  change.
  `pulp/audio/audio_facts.hpp` measures decoded audio offline, and
  `pulp/audio/render_gate.hpp` checks those facts against render rules.
  Both are `Pulp::audio` infrastructure with empty capability-key lists.
  When either header changes, refresh its registry fingerprint and regenerate
  its surface record. The SDK inventory covers installed headers even when
  a feature is exposed only through the CLI.
  In `pulp/signal/units.hpp`, the beat-division mapping is capability support.
  The one-pole coefficient calculation is a scalar conversion, so precision
  changes there update the header fingerprint and keep the existing capability key.
  `pulp/signal/modal_bank.hpp` is infrastructure. Check that retunes preserve
  active resonator state and that reactivated modes start silent before
  refreshing its fingerprint.
- **Freeze-loop capture supports the beat-repeat kernel.**
  In `pulp/signal/freeze_loop_sampler.hpp`, the effective baked crossfade
  must fit the selected loop. Keep the short-loop seam regression when
  changing capture math. Refresh the registry fingerprint and surface record
  while keeping the existing `signal.beat-repeat-kernel` capability key.
- **The history is a chain.** Order comes from each entry's `parent`, not from
  file names. An entry holds only the objects no earlier entry stores, so the
  directory holds the same bytes the single file did. A state is recorded by
  adding one file; no file is ever modified. Two states recorded after the
  same tip (a fork) merge without a conflict; `--check` reports
  `capability history forks after <digest>`. On a branch, keep the base's
  entries and drop your own (`agent_capability_store.py reset origin/main`,
  then `agent_capability_rederive.py`); a bare `--write` orders the two sides by
  digest, not by which is the base, and the append-only check then refuses it.
- **Reset to a base with the store, not a checkout.** `git checkout origin/main
  -- docs/status/agent-capability-surface` keeps any record the base lacks.
  `python3 tools/scripts/agent_capability_store.py reset origin/main` makes both
  directories hold exactly the base's records (it reads a base in either
  layout). `agent_capability_rederive.py` does this itself before its `--write`.
- **A branch cut before the split** merges `main` as a modify/delete on the
  single files and, if it added a catalog row, a `header_fingerprint=` literal
  that `--check` refuses. Repair: `git -c rerere.enabled=false merge
  origin/main`, take the deletion (`git rm` both single files), run
  `python3 tools/scripts/agent_capability_manifest.py --migrate-fingerprints`
  (moves each literal into its fragment and refuses a disagreement), then
  `agent_capability_rederive.py` and `--check`.
- **Lossless, and proven so.** `test_agent_capability_store.py` regenerates the
  replaced files from the commit that split them and compares them byte for
  byte, checks that every removed catalog literal became its header's
  fragment, and shows two branches adding different capability headers touch
  disjoint files and `git merge-tree` merges them while the single-file layout
  conflicts (the negative control).

What the layout does not change: a capability row still lives in a shared
`agent_capability_catalog_*.py` module, and `docs/status/agent-capabilities.json`
still commits the installed `counts`, so two branches adding capabilities can
still meet there.

## Sample page ownership review

`pulp/audio/sample_resource.hpp` is reviewed infrastructure. Render reads pin
one immutable page window without taking shared ownership. Owning snapshots,
publication and reclamation remain control-side operations. Check the lock
probe and destruction-thread regression before updating its registry
fingerprint and surface record. Retired windows can remain owned until a
publication observes no active readers; do not reclaim them from a callback.

## Pitched feedback delay review

`pulp/signal/pitched_feedback_delay.hpp` is reviewed infrastructure. The
configured maximum delay bounds the echo time. Power-of-two ring padding
only supports index wrapping. After formatting an edit to this header,
refresh its registry fingerprint and regenerate its surface record.

## Convolver lifecycle review

`pulp/signal/convolver.hpp` is reviewed infrastructure. Its synchronous IR
load starts a cold stream, while staged swaps preserve input history for a
crossfade. Review those lifecycle contracts separately when refreshing its
registry fingerprint. A synchronous load must own only the newly loaded IR;
retained fade state is released off the audio thread. Keep the fingerprint
change limited to this header and regenerate its surface fragment.

## Probe-contract comments still change binding fingerprints

Clarifying consumed-edge probe semantics in a public binding header changes its
fingerprint even when the record layout and declarations stay unchanged. Review
the final header bytes, run `agent_capability_manifest.py --accept-fingerprint`
for that named include, then `--write` and `--check`. Inspect the diff to retain
only the corresponding fingerprint and surface-header records; preserve unrelated
records and leave capability counters at their base values.

`pulp/format/processor.hpp` is a binding header too, so ANY edit to it (a new
inline accessor, a side table in `detail`, a comment) fails the
`agent-capability-manifest-check` ctest with "public header fingerprint
mismatch" until the new digest is accepted the same way. Format-adapter work
that never touches a capability still trips it; budget the
`--accept-fingerprint pulp/format/processor.hpp` + `--write` + `--check` step
into any change to that header. Run the script without `python3 -I`: it imports
modules beside it, and isolated mode hides them (`ModuleNotFoundError`).

## Why open PRs no longer conflict on these files

Before 2026-11-08 nearly every capability PR went DIRTY against `main` on the
same lines: the hand-bumped `SURFACE_INVENTORY_VERSION` constant, the matching
`inventory_version` line in `agent-capability-surface.json`, and the ledger's
aggregate `counts` block. Each PR moved a shared total, so whichever landed
second conflicted, and the strict up-to-date rule turned each conflict into
another full macOS gate. Two rules remove the shared lines:

- **The ledger commits no totals.** `agent-capability-surface.json` holds one
  sorted record per header and nothing derived from them. Totals come from
  `agent_capability_surface.surface_counts(headers)`. A ledger carrying
  `counts` fails the schema. (Two PRs that both wrote the same total used to
  merge cleanly to a WRONG number that only `--check` on main noticed.)
- **The history's last entry is always the current assigned state.** An
  assigned state is recorded the moment `--write` produces it, which is
  normally the version-at-land bump. A branch change is then always pending
  against it, so no branch bumps a counter. A state assigned before this rule
  (a hand bump) is recorded by the first branch that changes it; every branch
  appends byte-identical text at the same place, which git merges cleanly.
  `agent_capability_rederive.py` reads the base's history and leaves a moved
  counter at the base value whenever it can be pending.

What still conflicts, correctly: two PRs that edit the same header's record or
fingerprint, and two PRs that add capabilities (`agent-capabilities.json` keeps
its installed `counts`, which consumers read, and the rows share a catalog
module). Two PRs that add headers at neighbouring sorted positions no longer
meet: each record is its own file. The capability counter lines themselves
never move on a branch.

One case still needs a hand bump: a **mixed** base, where one counter is
pending and the other is an assigned state the history never recorded
(`counters_that_can_stay` returns False for that side; `--write` refuses with
"public surface changed without an inventory_version increase"). Re-derive;
it bumps only that side. The next version-at-land bump records the state and
ends the case; `--assign-pending` also records an unrecorded assigned state
when nothing is pending. Do not hand-bump in any other case, since that brings
back the race. `--check` enforces it: past the protected base, the history may
gain only the base's own state or its `--assign-pending` assignment (the base
material with each pending counter + 1), so a branch that records its own
hand bump fails with "neither the protected base's own state nor its
version-at-land assignment". A mixed-base hand bump stays pending and records
nothing, so it is unaffected.

**`main` is a mixed base right now (2026-11-08)**: `manifest_revision` 91 is
pending, `inventory_version` is assigned (209 at the time of writing; branches still hand-bump it), and the history's last entry is
still at inventory 200. Until the next `chore: bump versions` runs
`--assign-pending` (which records the state), a branch that touches a public
header still needs a hand bump of `SURFACE_INVENTORY_VERSION`: re-derive, and
pick past any integer an open PR already holds. The recording rule must merge
before that next release bump so the bump is the one that heals `main`; once
`--status` shows `main` fully recorded, this paragraph is history.

A new header that is not a generator-facing capability takes an
`infrastructure` row in `agent_capability_registry.py` with the
`shasum -a 256` of the header bytes and an empty `capability_keys`; it needs
no `REVIEWED_MINIMAL_TARGETS` entry (that map is for capability-bearing
headers). A legacy header whose bytes change (`wav_decoder.hpp` gaining
`interpret_wav_format`) leaves the frozen baseline alone and gets the same
kind of row; `--write` then reports it as reviewed and the baseline count
shrinks by one.

The bounded G6 `pulp/host/voice_bank_binding.hpp` and its amended
`signal_graph_subgraph.hpp` are reviewed host infrastructure, not advertised
generator capabilities while saved-bank activation and paced realtime proof
remain open. The bounded sustain and channel-mode behavior is exercised by the
installed consumer, but does not establish those remaining lanes. Register both
in `REVIEWED_HOST_HEADERS`, classify
both with measured fingerprints, regenerate the surface, and update the
current checkout's consumption census after staging the new header. The
installed consumer and production-source mutation proof exercise the public
`Pulp::host` target.

The fingerprint is over the header's bytes, so a comment-only edit to a covered
header costs the same row and inventory bump as a signature change; when a
contract note or a behavior fix can live in the `.cpp`, put it there. A
header-only class such as `sample_resource.hpp` has no `.cpp` to hide in, so
its fix takes the row and the bump; say so in the commit rather than reverting
the fix to dodge the gate.

Some header fingerprints are pinned outside this registry too, which raises
the cost of a comment-only edit further. The sequencer exposure ledger carries
the registry's fingerprint string as an evidence needle
(`pulp/playback/audio_renderer.hpp`), so refreshing it stales a released
row's needle. A `legacy_unreviewed` header (`pulp/audio/wav_metadata.hpp`)
cannot change bytes without a reviewed classification. Before keeping a
comment edit in a public header, grep `docs/status/sequencer-exposure` and
`tools/agent-capabilities/legacy-unreviewed-baseline.json` for its current
fingerprint, and move a comment-only note into the `.cpp` when either holds it.

## Offline phase-vocoder header review

`pulp/signal/phase_vocoder.hpp` is reviewed infrastructure. It allocates whole
buffers off the audio thread and has no installed agent capability. Preserve
exact unity and short-buffer bypass, finite phase history, and bounded phase
angles before narrowing to the sample type. Review numeric regressions before
refreshing its registry fingerprint and generated surface fragment. Endpoint
reconstruction needs separate evidence from steady-tone pitch measurements.

## Public-header fingerprint refresh

The cymbal, Karplus-Strong string and snare are reviewed infrastructure. The
cymbal and both string render paths read the delay before writing, so their tap
offset accounts for the pending write. A zero snare layer level ends that layer's
strike. Positive level changes preserve its envelope. When changing these
implementations, refresh the affected registry fingerprints and run the numeric
onset and layer lifecycle tests alongside the manifest check.

A usage note in `pulp/signal/biquad.hpp` still changes its reviewed fingerprint.
Refresh the `REVIEWED_HEADERS` entry and regenerate its surface record. Keep
the `signal.sos-cascade` capability contract unchanged when only the comment
changes.

Change the reviewed fingerprint in `agent_capability_registry.py` (a
`REVIEWED_HEADERS` row) or, for a binding header, with `--accept-fingerprint
<include>`, and let `--write` regenerate the header's record under
`docs/status/agent-capability-surface/headers/`. Hand-editing the hash in the
surface record as well makes `--write` see no surface change and refuse with
"surface inventory_version changed without a surface change". Host headers are
covered only when they appear in `REVIEWED_HOST_HEADERS`. A new `pulp/host/`
header outside that list is untracked: `--check` stays green while it is, and
a registry row for it fails with "reviewed public header is missing" until it
is added to that list.

When a SignalGraph or other covered public header changes bytes while its
consumer capability remains the same, refresh the reviewed SHA-256 in the
catalog and surface ledger and update any sequencer-exposure rows that name the
old version (the bump assigns `SURFACE_INVENTORY_VERSION`). Run
`python3 tools/scripts/agent_capability_manifest.py --check` and the sequencer
exposure checker before pushing. This keeps focused-header refactors visible
to installed-SDK consumers without turning an include-only change into a new
capability contract.

For implementation-only DSP refactors, review the primary and support header
fingerprints separately. The installed manifest can remain unchanged while the
surface inventory advances and the append-only history gains a full snapshot.
Keep that generated history transaction; its size does not make it unrelated
to the header change.

`pulp/signal/realtime_pitch_time_processor.hpp` is a support header for
`signal.source-filter-analysis`. Format it before hashing its bytes. Update its
`REVIEWED_HEADERS` fingerprint and run `--write` to regenerate the surface
record. The binding fingerprint changes only if the binding header changes.

Maintain three related artifacts:

- `agent-capabilities.json` is the installed consumer contract: curated keys,
  versions, digests, status, evolution, typed C++ bindings, and partial-coverage
  semantics.
- `docs/status/agent-capability-surface/` is the maintenance ledger, one record
  per public header in the covered roots: its byte fingerprint and its reviewed
  disposition.
- `tools/agent-capabilities/history/` is the repository-only, append-only
  evolution history checked against the protected Git tip, one file per
  recorded state. Shallow GitHub Actions checkouts fetch the immutable event
  base SHA when necessary. It stores each repeated object once, keyed by its
  SHA-256 digest; the combined document's `entries` lists entry digests, not
  material. Read entries with
  `agent_capability_history.history_entries(store.load_history(root))`, which
  expands them in full. Never edit an entry file by hand: `--check` re-encodes
  the history and refuses any difference.

The append-only history is generated as compact JSON. Keep every parsed entry
and its provenance, but avoid repeating indentation across the full snapshots:
the artifact must stay below GitHub's 100 MiB blob limit. After a regeneration,
verify the parsed entries are unchanged and check the byte count with
`du -sk tools/agent-capabilities/history`.

The consumer manifest, its schema, and the handoff schema install into the SDK.
Official release packaging stamps `agent-capability-handoff.json` only after
installation; it binds the exact SDK source SHA and platform to the installed
importer's SHA-256 plus the installed manifest's exact content and byte hash.
Schema v2 also records `ui_from_vellum`; the importer is `null` exactly when it
is true, since an SDK whose UI comes from Vellum ships no Pulp importer.
The release archive verifier must require and revalidate that identity at the
configured capability-handoff floor. The surface ledger, surface schema, legacy
baseline, and contract history are maintenance artifacts and must not be
installed.

The Vellum SDK install check uses the lock selected at configure time. Keep
that lock available through install so a hosted Linux trial can verify its
pin from a clean checkout.

When adding an installed SDK library in `PulpInstallRules.cmake`, register its
archive stem in `release_product_matrix.json` and classify every newly covered
public header here in the same change. A successful CMake export alone does not
prove the release archive or installed agent-capability contract is complete.
Tracing-only archives are the exception: `pulp-perfetto` and
`pulp-vellum-tracing` (the bridge's forwarder to the Vellum foundation's
Perfetto) install only from a `PULP_TRACING=ON` tree, which never produces a
release, so they stay out of `release_product_matrix.json`.
A library the export carries only because another target links it, such as
`pulp-wgsl` (pulp-render links it), installs its archive but no headers:
register the stem, and there is no public header to classify.

In the same file, never pass `install(DIRECTORY)` a path that may come from an
environment variable or a Python script without turning `\` into `/` first, as
`pulp_install_skia_tree()` does. CMake writes the path into
`cmake_install.cmake` unescaped, so on Windows `C:\Users` stops
`cmake --install` with a syntax error, and no SDK is installed.

Keep both separate from the unified runtime control platform. This contract may
describe what an SDK can design or generate; it must never contain runtime
operations, grants, policy, risk decisions, instances, activation, sessions,
revocation, or receipts.

`pulp authority list|query` is the routing-only navigator across this and the
other bounded machine authorities. For design-time capability questions it
must point to `agent-capabilities.json` and this manifest checker; it must not
copy capability rows into `authority-navigation.json`, treat an absent key as
unsupported, or infer any live state. In a source checkout it binds its answer
to the checkout registry. In a downstream project it resolves the exact SDK
selected by `pulp.toml` without materializing it; otherwise an SDK-installed
CLI may bind to its adjacent `share/pulp/authority-navigation.json`.
Source-only routes report unavailable, and a missing selected SDK never falls
back to another installed version.
The standalone CLI-only release archive has no SDK registry and must fail
clearly rather than search another checkout or SDK. A reported
`query_or_validator` is descriptive guidance only and is never executed by the
navigator.

The installed SDK also ships canonical runtime-control headers, CMake helpers,
and control-authoring examples. Their presence in the same install tree does
not make them agent-capability rows: keep runtime-control operations and policy
out of `agent-capabilities.json`, and keep the capability surface ledger focused
on the design-time public-header contract.

The A3 GPU startup-health surface is a concrete example. The installed
`ControlGpuHealthProvider`, `ControlGpuHealthViewAdapter`,
`ControlGpuHealthReadExecutor`, and `pulp.gpu-health-read-result.v1` types are
runtime control plumbing. `ControlGpuHealthViewAdapter` links no UI library: the host supplies PNG decoding and the content floor through `Config::analyze_png` (Standalone passes the view layer's analysis; `pulp-vellum-components` provides a Vellum-backed one). Do not add `dev.pulp.gpu/health.read@1`, its grants,
instances, receipts, measurement campaigns, or B4 disposition to
`agent-capabilities.json`. A public-header ledger classification, where one is
required by the covered roots, records only that the header was reviewed; it
must not turn this runtime operation into a generator-facing design capability.
The checkout-only `gpu_first_visible_a3_campaign.py` runner is also runtime
acceptance tooling, not an installed SDK capability: do not add its adapter
request/receipt schemas, 10+10 lifecycle ledger, or source-binding receipt to
the design-time capability catalog.

The same classification holds when that surface grows a producer.
`FrameObservation::gpu_submission_observed` is now fed by two `WindowHost`
queries (`supports_gpu_submission_evidence()`,
`last_frame_gpu_submission_observed()`). Those are public installed-header
additions and get a public-header ledger classification like any other, but
they stay OUT of `agent-capabilities.json`: a host telling the inspector whether
its last frame reached an output is runtime control plumbing, not a
generator-facing design capability, and a plausible `WindowHost::` prefix is not
evidence otherwise.

A stopped-install runtime observer can change a reviewed header without adding
an advertised design capability. Refresh the affected fingerprints and inspect
the generated manifest diff: its legacy method projection can change even when
all curated capability contracts stay identical. Bind related pending exposure
evidence to the specific API or header fingerprint, not a literal global
`SURFACE_INVENTORY_VERSION`; an unrelated inventory update must not invalidate
that evidence. None of these source checks establishes installed execution.

The G-7 control and event edge probe API is runtime diagnostics plumbing. Keep
its public header fingerprint and surface inventory current when probe members
change, but do not advertise probe attachment or live edge observation as a
generator-facing capability.

### A legacy header that changes bytes cannot be re-fingerprinted

`tools/agent-capabilities/legacy-unreviewed-baseline.json` is FROZEN: it may
only shrink, through explicit reviewed classifications, so editing a
`legacy_unreviewed` header's fingerprint there (or adding a new header to it)
fails with `legacy baseline digest changed` / `must retain exactly N frozen
entries`. The recorded path when such a header changes (2026-10-15,
`pulp/signal/lfo.hpp` gaining `set_band_limited` / `next_mean`): give the
header a reviewed row in `agent_capability_registry.py` (`capability_support`
with the key it serves and a durable rationale), register its owner in
`REVIEWED_MINIMAL_TARGETS`, do the same for any new sibling header, then run
`agent_capability_rederive.py` and `--check`. The baseline file itself is not
edited; the header simply stops being legacy.

A header that serves no capability (a plain DSP primitive such as
`waveshaper.hpp`, `svf.hpp` or `tpt_filter.hpp`) takes an `infrastructure` row
with empty `capability_keys` instead, and needs no `REVIEWED_MINIMAL_TARGETS`
entry. Its fingerprint is the SHA-256 of the header bytes (`shasum -a 256`).
`agent_capability_rederive.py` derives `SURFACE_INVENTORY_VERSION` as the
protected base's value plus one and overwrites a hand-set value, so set the
sequencer-exposure rows that quote it to the derived number after rederiving,
not before.

## Classify the change

For a new public header or symbol:

1. Decide whether it is a generator-facing capability. Do not infer this from a
   plausible class name.
2. If yes, add an explicit row to `EXPORTS` in the domain-appropriate
   `tools/scripts/agent_capability_catalog_*.py` module, add typed bindings for
   every advertised entrypoint/operation, and record the current header
   fingerprint. Add a nonempty `_link_probe` that constructs or invokes the
   real API rather than merely taking `sizeof`, and start a new key at contract
   version `1.0`. `agent_capability_manifest.py` assembles those catalogs; do
   not put capability rows back into that orchestrator.
3. If no, add a reviewed header classification to
   `tools/scripts/agent_capability_registry.py` instead:
   `capability_support`, `infrastructure`, or `unsupported_capability`. Give a
   durable rationale. Never grow the frozen `legacy_unreviewed` baseline.
4. Leave `SURFACE_INVENTORY_VERSION` and `MANIFEST_REVISION` at the base
   value; the version-at-land bump assigns them (see the top of this skill).

Worked example: extending `pulp/signal/spectrogram.hpp`
(FrequencyAxis double overloads) changed the bytes of a header the ledger held
as frozen `legacy_unreviewed`. The fix was step 3, not a fingerprint refresh:
add an `infrastructure` row for it in `agent_capability_registry.py` with the
measured digest and a rationale, then `--write` with the counters left at the
base. (That day it took a hand-picked 203 past three taken integers; the
recorded-history rule above removed that step.) Plain
`--write` keeps refusing with "public header fingerprint changed" until the
classification exists; that refusal is the gate working, not a tool fault.

For overloaded C++ free functions, keep the public `qualified_name` as the real
API name and give each overload a distinct binding role. Use private generator
metadata for an explicit `static_cast` address expression so the generated
compile fixture proves the intended signature without leaking fixture syntax
into the installed contract. Each overload still needs its own operational
probe with arguments that select and invoke that overload.

If generation reports that a new public header is unclassified or has no
covered public target owner, do not retry `--write` or add a blanket exception.
Add the curated capability or reviewed disposition first, register the exact
minimal owner in `REVIEWED_MINIMAL_TARGETS`, and then regenerate. A capability
binding alone cannot establish which installed CMake target owns its header.

For a non-static member-function binding, keep the public `qualified_name` as
the real class-qualified method, provide an exact pointer-to-member
`address_expression`, and use an explicit-object `member_function_call` probe.
The generator must retain address references with `auto volatile`; `auto *`
cannot represent a pointer-to-member. The installed-SDK suite runs the matching
operational probe independently for every binding, not only in the aggregate
capability consumer.

A new TSP algorithm is therefore detected automatically but not advertised by
guesswork: the new/changed public header fails the ledger gate until its owner
makes the explicit registration or non-capability classification.

For a fixed-capacity record algebra such as `music.pattern-development`, bind
the stable record, error, configuration, and result types as well as every
advertised free function. Each free function needs its own operational probe;
a type-only row or one aggregate probe cannot establish that installed
consumers can execute density, fill, set-algebra, ID, and morph operations.
Keep scheduling, clocks, note ownership, and publication outside this manifest.

For bounded sampled-target FIR design, register the public
`pulp/signal/fir_design.hpp` entry point as `signal.fir-design`, keep it
offline-only, and have the generated compile fixture invoke an empty-target
request in addition to taking the exact function pointer. This preserves the
contract's proof that the published binding is operational rather than merely
type-visible.

For a bounded event-domain MIDI player such as `midi.linear-step-player`
(`pulp/midi/step_player.hpp`), follow the `midi.arpeggiator` row shape: one
`cpp_type` binding on the template entrypoint with a `member_call` probe that
default-constructs it and invokes a const query, and add the new key to the
`capability_keys` list of each support header the kernel actually includes
(e.g. `utility_contract.hpp`), not to every MIDI support header.

`pulp_add_plugin(UI_SCRIPT ... UI_ENGINE vellum)` selects the Vellum editor
package for a script-only plug-in. Plain `UI_SCRIPT` uses the legacy builder
and AutoUi stays on the legacy view path. The shared `editor_ui_source.hpp`
belongs in the consumption census. Vellum audio widgets still need script
factory registration and a data-channel adapter.

For an existing capability change:

- Update the reviewed header fingerprint for every public-header byte change,
  even when the consumer contract is unchanged. Increase the surface inventory
  version. `--write` cannot do the first of those for you: it reports the
  measured digest and exits nonzero, because a generator free to restamp a
  fingerprint would silently launder every unreviewed header edit. Paste the
  measured digest over the declared one in `agent_capability_registry.py`, bump
  `SURFACE_INVENTORY_VERSION` in `agent_capability_manifest.py`, then `--write`.
- Exception: when the only stale fingerprint is a binding header's fragment
  (e.g. `tools/agent-capabilities/fingerprints/pulp/format/processor.hpp.json`,
  which pins `processor.hpp` for `process_block`) and no capability's surface
  moved, run `--accept-fingerprint <include>` and `--write` WITHOUT bumping
  `SURFACE_INVENTORY_VERSION`: the bump is refused with "surface
  inventory_version changed without a surface change". A Processor virtual
  that no capability exposes (an editor hook, say) is exactly this case.
- Before choosing the next `SURFACE_INVENTORY_VERSION`, check whether an open
  branch already claimed it. Two branches that both bump 79 to 80 do not
  conflict — the edits are identical, so git merges them silently and the
  surface ends up recorded under a version that describes two different
  inventories. Nothing downstream catches that, because each side passes
  `--check` on its own.

  ```sh
  for p in $(ghapp api "repos/Generous-Corp/pulp/pulls?state=open&per_page=100" --jq '.[].number'); do
      ghapp api "repos/Generous-Corp/pulp/pulls/$p/files?per_page=100" \
          --jq '.[] | select(.filename=="tools/scripts/agent_capability_manifest.py") | .patch' 2>/dev/null \
          | grep -q "^+SURFACE_INVENTORY_VERSION" && echo "PR #$p claims a version"
  done
  ```

  Skip past any claimed integer rather than racing for it; the values only have
  to be distinct and increasing, not contiguous. `ghapp pr list --state open
  --json number,files` answers "does any open PR touch the manifest file" in
  one call; filter it before fetching any patch. A stacked branch (one PR
  based on another) takes the next integer again: the base PR claims N+1, the
  stacked one N+2, and each repoints any pending needle that pins the integer.
- A new header under a covered root also moves the consumption census
  (`docs/status/consumption-profiles.json`; `test_consumption_census.py`
  `HeaderNameDrift`). That test reads names from the git index, so it keeps
  failing until the header is tracked. Regenerate with
  `consumption_census.py --build-dir <this checkout's build> --write`; pointing
  `--build-dir` at a sibling worktree's build rewrites every include root to
  the other tree, so for a stacked branch without its own build add the one
  header line by hand instead.
- Do not pin a counter integer as a sequencer-exposure evidence needle
  (`"SURFACE_INVENTORY_VERSION = 95"`): the bump that assigns the counter stales
  the row. Name the API or header fingerprint the row is about instead.
- A summary-only edit to a capability row is not a contract change: raising
  `contract_version` for it is refused ("contract_version changed without a
  contract change"). Leave the version, bump `MANIFEST_REVISION`, and let
  `--write` regenerate the installed manifest.
- A byte change to a header still classified `legacy_unreviewed` cannot be
  repaired by restamping `tools/agent-capabilities/legacy-unreviewed-baseline.json`.
  `FROZEN_LEGACY_COUNT` and `FROZEN_LEGACY_DIGEST` in
  `agent_capability_surface.py` pin that file, so editing a fingerprint there
  and moving the constants to match is exactly the laundering the frozen
  baseline exists to prevent. Graduate the header instead: add a reviewed
  disposition for it to `agent_capability_registry.py` with the measured
  fingerprint and a durable rationale, and leave the baseline untouched. The
  reviewed branch is consulted ahead of the baseline, so the stale baseline
  entry is simply no longer read; dozens of headers already sit in both.
- `--write` appends a snapshot to
  `tools/agent-capabilities/contract-history.json` (only the changed objects,
  typically a few kilobytes) only when the change moves `MANIFEST_REVISION` or `SURFACE_INVENTORY_VERSION`.
  The snapshot is the previous published state, so a refresh that leaves both
  counters alone (a catalog binding's `header_fingerprint`) appends nothing,
  and the next counter move records the state it started from. `--check` never
  requires a snapshot at the current version. Before this rule, a
  fingerprint-only `--write` appended a same-version snapshot that then sat in
  the append-only history for good.
- Increase the capability minor version for compatible additive contract
  changes.
- Increase the capability major version when a binding is removed, renamed, or
  replaced, or when lifecycle, RT, state, seed, domain, units, latency, tail, or
  scheduling semantics change incompatibly.
- Keep `seed_model` and `determinism` separate. When
  `determinism-contract-v1` is required, every live row must declare
  repeatability, block-partition behavior, platform scope, and whether transport
  history is an input. Strengthening a determinism promise is additive;
  weakening or removing one requires a major increase or a new successor key.
- Treat a minor-0 row with no `determinism` as unspecified. Consumers that
  require determinism must reject it and must reject unknown required features.
- Leave the capability version unchanged for summary-only wording. The generated
  digest excludes the summary but covers the material contract.
- Keep numeric parameter ranges/defaults/choices in `forge-catalog.json`; use a
  `forge_descriptor` reference instead of copying them.

For realtime capability implementations, do not treat a short-range
`std::stable_sort` as allocation-free merely because the macOS/libc++ probe is
green. libstdc++ may allocate scratch space for every non-empty range while
libc++ keeps small trivially-copyable ranges in place. Prefer a bounded
in-place stable ordering algorithm when the capability already declares a
fixed maximum, and size the allocation negative control beyond libc++'s short
in-place threshold so either standard library can expose a regression.

For removal:

1. First publish the live capability as `status: deprecated` with a matching
   deprecated evolution state and ordered lifecycle versions. A capability that
   is active in the protected base may not be removed in the current change.
2. In a later published revision, add a `status: removed` capability tombstone
   with its introduction/deprecation versions, last version, and digest before
   deleting the row. Never reuse a tombstoned key.
3. Add a surface tombstone with the immediately prior reviewed header
   fingerprint before deleting a
   covered public header.
4. Increase the manifest and surface inventory revisions as applicable.
5. Preserve tombstones permanently; do not rewrite history. Replacement keys
   must exist, may not reference themselves, and may not form cycles.

## Interpret support honestly

The published capability table now includes bounded, versioned registered clip
content and trusted note-renderer hooks. Keep that row aligned with the compile
contract: note output/reset state only, a 4096-note fragment cap, and explicit
refusal of trimmed nesting and nondefault-production wire serialization.

- A live capability row's `status` is the explicit support claim. Use only
  `stable`, `usable`, `experimental`, `partial`, `unsupported`, or `deprecated`;
  never publish planned work.
- A header classified `unsupported_capability` is an explicit negative claim.
- `legacy_unreviewed` means only that no machine-readable claim has been
  reviewed yet.
- Coverage is currently `partial`, so an absent key means unknown, not
  unsupported.

## Character delay header review

`pulp/signal/character_delay.hpp` is reviewed infrastructure without capability keys. Its loop keeps
what enters it, so a review checks the input side first: samples that are not finite must enter as
silence, and output for finite input must not change. Refresh its registry fingerprint, then run
`--write` and `--check`.

## LFO sampling header review

For a change to `pulp/signal/lfo_sampling.hpp`, verify the four sampling paths
in `test/test_lfo_sampling.cpp`. Point and band-limited sampling use phase zero
for a non-finite phase. The cumulative integral and interval mean return zero.
Keep finite-phase behavior unchanged when repairing those fallbacks. Record the
reviewed fingerprint in `agent_capability_registry.py` and run `--write` and
`--check`.

## Reuse the spectral-mask processor

`signal.spectral-mask-processor` is the shared streaming STFT/WOLA layer for
products that apply authored spectral gain tables. Installed-SDK consumers
include `<pulp/signal/spectral_mask_processor.hpp>` and link `Pulp::signal`.
Prepare it off the audio thread, publish layouts or compiled tables from a
control thread, and call `process()` or `process_frame()` on the audio thread.
The processor owns frame-boundary table adoption, gain interpolation,
overlap-add reconstruction, latency reporting, and latency-aligned dry/wet.

Sample-scheduled host automation is the bounded exception to control-thread
publication. A single audio owner may call `set_layout_rt()` with the latest
fixed-capacity layout while applying events at their block offsets. The
processor copies that layout into prepared storage and compiles/adopts it only
at the next spectral-frame boundary, without allocation, locks, or a
control-thread round trip. Do not call `set_layout_rt()` from multiple writers
or use it as a replacement for UI/state-restore `publish_layout()`; the two
paths deliberately keep separate writer contracts and converge only at the
audio owner's frame-boundary adoption point.

Use categorical mask entries for true mute: a muted bin is multiplied by exact
zero, not represented by a finite decibel floor. Reuse this processor for
zoomable filter banks, spectral gates, freezes, morphing, and related products
instead of rebuilding an application-local STFT lifecycle or publication
protocol. Analyzer snapshots and captured-frame storage are separate layers;
do not infer them from this capability or duplicate them inside the processor.

Before presenting every authored band as independently controllable, call
`analyze_spectral_band_resolution()` with the product's layout, sample rate,
and FFT size. Its fixed-capacity report counts directly owned viewport bins per
band and excludes exterior edge-band extension. `fully_represented() == false`
means the UI or profile selector must disclose the resolution limit, select a
higher supported geometry, or use a different filter architecture; zoom alone
cannot create additional FFT bins.

## Reuse the realtime visualization bridge

`pulp::dataplane::VisualizationBridge` (`<pulp/dataplane/visualization_bridge.hpp>`,
target `pulp::dataplane-audio`; the `pulp::view::` spelling still compiles) is
the shared realtime-safe audio-to-UI tap for spectrum, waveform, and meter
consumers. It links no view layer, so a headless host or a non-Pulp editor can
use it. Configure it while fully
quiescent, call `process()` from the audio callback, and give exactly one UI
thread ownership of `poll()` plus the snapshot reads. The callback path only
meters and copies into fixed SPSC storage; FFT and waveform assembly happen in
the bounded, non-realtime `poll()` call.

`read_spectrum()` and `read_waveform()` remain cheap snapshot reads for source
compatibility. They do not analyze newly captured audio. A consumer that needs
fresh data must schedule `poll()` first, then read or use the explicit
`peek_spectrum()` / `peek_waveform()` aliases. Treat capture overflow, rejected
channel topology, and positive-length missing-channel callbacks as continuity
breaks: the bridge advances its epoch and never joins audio across the gap.
Keep `configure()` and `reset()` quiescent; neither is concurrent with the
audio producer or UI consumer.

## Regenerate and validate

Do not use the bootstrap or unpublished-migration switches during normal work.
When the base branch has already advanced either counter, recompute the next
`MANIFEST_REVISION` and `SURFACE_INVENTORY_VERSION` from that exact base before
running `--write`; replaying stale projection counters can silently reuse an
already-published contract identity.
Use Python 3.10 or newer: transactional generation uses modern standard-library
APIs such as `zip(..., strict=True)`, so an older system `python3` can fail before
validating the contract. Run installed-SDK capability tests from a Release build.
A Debug/coverage build is an invalid positive control because the installed SDK
guard intentionally refuses unacknowledged Debug SDK consumers. Also keep the
build tree free of stale nested SDK install prefixes: archive-mutation checks
require one owning build-tree library per target, and an old consumer-smoke
`prefix/lib` can create a false duplicate-owner failure. Move such generated
fixtures aside and rerun the same test before changing capability code or
weakening the archive check.

Run:

```bash
python3 tools/scripts/agent_capability_manifest.py --write
python3 tools/scripts/agent_capability_manifest.py --check
python3 tools/scripts/test_agent_capability_manifest.py
cmake --build build --config Release --target pulp-test-agent-capability-compile
ctest --test-dir build -C Release -R '^agent-capability-' --output-on-failure
```

The installed-SDK test must install to an isolated prefix, verify maintenance
artifacts are absent, read the installed schema and manifest, and independently
compile/link/run every capability and every typed binding against only its
declared minimal target. The positive consumers may share one CMake configure
and bounded parallel build, but each proof must retain its own source, executable
target, declared-minimal-target link, CMake File API isolation inspection, and
process execution. Coverage validation must reject missing, duplicate, or wrong-
target proofs before configuration. The test must reject wrong-target
declarations and checkout-path leakage, and use configuration-aware build/install
and executable paths. Because that proof can take roughly 18 minutes when every
consumer is configured and built serially on an Apple runner, its CTest
registration carries `slow-affected;agent-capability-installed-sdk` (every
lane's `slow` exclusion matches it). Ordinary PR and merge-group corpora exclude
it, but `classify_changes.py` restores the exact
test on the parallel macOS and Linux matrix legs when the diff touches capability manifests,
schemas, history, registries/generators, vocabulary, install rules, or their
compile tests. All CMake target/export definitions are included because an
`INSTALL_INTERFACE`, exported dependency, or target-name change can break the
isolated consumer even outside `PulpInstallRules.cmake`. A selected documentation
surface also forces allocation of the containing native job; unknown or
unavailable diffs run it fail-closed. Keep that
affected-surface step (macOS is the required queue context; Linux preserves its
platform-specific export proof) and the unfiltered main/nightly proof when changing its
label or registration; `slow` alone is not authorization to stop enforcing it.
When checking CMake File API include paths, permit paths outside the install
prefix only when CMake marks them as system includes; transitive platform and
third-party headers may be legitimate, but non-system source/build leakage is
still a failure. When finding build-tree archives for mutation controls, exclude
the staged install prefix because retrying the test leaves installed archives
under the build directory.
The official-SDK handoff self-test separately covers exact identity plus wrong
source SHA, importer hash, capability hash, and schema-invalid documents.

`test/cmake/quality_tests.cmake` is also the registry for capability-manifest
and adjacent policy self-tests. When adding a new Python policy test there,
register the test explicitly in the same change; merely creating a
`tools/ci/test_*.py` file does not make CTest execute it.

That registry also runs the browser DPR adapter self-test. Keep its exact
Playwright-version, artifact-confinement, product-digest, typed-metric, timer
calibration, logical-input, and same-content fidelity negatives registered;
an executable measurement script without the CTest entry is not maintained
evidence tooling.

That registry also carries the trusted Vellum merge self-test. Keep its clean
base+head positive control and real content-conflict negative control together:
the required gate must prove it can construct the exact two-parent candidate,
and that the same constructor refuses a conflicted candidate before validation.

The surface fingerprint is intentionally conservative SHA-256 over full header
bytes. Do not weaken it with regex symbol extraction. A future pinned-Clang AST
inventory may reduce comment/private-detail churn only if its version and
toolchain are pinned and mutation tests retain add/remove/change detection.

Because the fingerprint covers full bytes, **editing only comments in a
capability header is a surface change** and `--write` will refuse it twice
before it succeeds. The declared fingerprint lives in the catalog source, not
just the generated JSON, so the order is: edit the header, then replace every
occurrence of the old digest in the owning `agent_capability_catalog_*.py`
(one per binding, so a single header can hold a dozen copies), then raise
`MANIFEST_REVISION` and `SURFACE_INVENTORY_VERSION`, then run `--write` once.

Derive both counters from the CURRENT protected base every time. A capability
transaction can land while yours waits in the merge queue, which takes the
numbers you reserved and leaves your branch conflicting on exactly those two
constant lines. Re-read them from main and regenerate rather than resolving
that conflict by hand.

**Do that with the tool, not by hand:**

```bash
python3 tools/scripts/agent_capability_rederive.py --print   # read-only: what would change
python3 tools/scripts/agent_capability_rederive.py           # rewrite both, then --write
```

**Merge the protected base first; the tool refuses otherwise.** Rederive
compares this tree against the base, so on a branch that is behind the base,
every change the base made since the branch point reads as this branch's own. It
bumps a counter for them, and `--write` appends a full history entry (about
20,000 lines, the size of every entry) that records the base's material rolled
back: an untouched header's fingerprint reverting to its old value. So it
refuses, writing nothing, unless the base tip is an ancestor of `HEAD`, or a
merge in progress has the base as its incoming commit. The refusal names the
base sha and, as a hint, the fingerprinted headers that differ; the fix is
`git merge origin/main`, then re-run. A shallow clone cannot prove ancestry and
refuses too; fetch the full history. A correct run on a merged branch appends at
most one entry and leaves every existing entry byte-identical.

It resolves the same protected tip `--check` uses, compares this tree's
generated material against the base's with the counter excluded, and moves each
counter only when its own material actually moved. That asymmetry is the part
worth not hand-rolling: **over-bumping is not the safe direction.** Advancing a
counter whose material is identical fails the opposite rule,
`... changed without a manifest change`, so "bump both to be safe" trades one
red gate for another.

**A taken counter does not always announce itself as a conflict.** Re-read both
counters after *every* merge of the protected base, not only after git reports
one. When two lanes reserve the same next integer, the two sides hold
character-identical constant lines, so the merge is clean and silent — and the
*increase* is what gets annihilated: the surface has changed (your fingerprint)
while the counter equals the base again. That surfaces much later as
`STALE: public surface changed without an inventory_version increase`, on every
platform at once, naming generated files the diff appears not to touch.

Recovery needs the surface document reset **first**. `--write` derives from the
on-disk artifact, which already carries your fingerprint at the taken counter,
so raising the counter alone fails the opposite rule instead:

```bash
python3 tools/scripts/agent_capability_store.py reset origin/main
python3 tools/scripts/agent_capability_rederive.py
```

Reset that one document and nothing else. The same digest also lives in
`REVIEWED_HEADERS` in `tools/scripts/agent_capability_registry.py`, and that copy
must keep the NEW value — resetting it too restores the stale digest and
reproduces the original failure. No integer is picked by hand: `rederive.py`
resolves the protected tip, so it lands on whatever is free.

It refuses rather than guesses when the surface has unresolved problems — a
changed header with a stale fingerprint has no stable material to derive from,
and its fingerprints must be refreshed first. Counters are decided LAST.

Re-running it is idempotent: the counter a tree currently holds is not evidence
of anything, so a tree already carrying a stale reservation is derived back
down to what its material justifies.

### A digest lives in a catalog module, not only in the registry

A reviewed public header's fingerprint can be declared in **either**
`agent_capability_registry.py` (as a `REVIEWED_HEADERS` entry) or a
binding header's fragment, `tools/agent-capabilities/fingerprints/<include>.json`
(it used to be a binding's `header_fingerprint` literal in an
`agent_capability_catalog_*.py` module).
`--check` names the header and both digests but not the file, and grepping the
registry for a header that is declared in a catalog finds nothing — which reads
as "not tracked" rather than "declared elsewhere". Find the declaration by the
**expected digest**, which is unique:

```sh
grep -rn "<the expected sha256 from --check>" tools/
```

`tools/agent-capabilities/history/` and `docs/status/agent-capability-surface/`
will also match; they are the recorded snapshot and the generated ledger, never
the declaration. For a binding header the declaration is the fingerprint
fragment; refresh it with `--accept-fingerprint <include>`.

### The push gate runs `--check` for you — but only against a resolved base

`gates.sh` and `.githooks/pre-push` both run `--check` before a push, whenever
the diff touches an installed public header or a capability registry/manifest
path. Both pass `PULP_AGENT_CAPABILITY_BASE_REF` set to a **resolved commit**,
never the base's name, because a bare run resolves the *merge base* while CI
forces the *base tip*, and those disagree: measured on one tree in one second,
80 against the merge base and 82 against the tip — and 80 was exactly the
number a branch had already carried into the merge queue. Reproduce a CI
verdict the same way rather than trusting a bare local run.

Two things the gate deliberately does not hide:

- A base that does not resolve prints `SKIPPED` and says a skip is not a pass.
  Nothing green is implied by silence there.
- A branch touching none of those paths is skipped with its reason printed. It
  cannot take a counter, so there is nothing to go stale.

This matters more than the other push gates because the failure is
**unrepairable after the fact**. The merge group is the only place that sees a
stale counter, and a pull request that has entered the merge queue refuses a
push with `GH006: … Branches that are queued for merging cannot be updated` —
so the fix is locked out by the same queue that is about to reject the branch.
Removing it from the queue is itself gated (`queue-removal-guard: refusing
unaudited merge-queue removal`), which leaves waiting for eviction as the only
unprivileged route. Fifteen seconds before the push replaces roughly an hour of
merge-group time plus a queue lockout.

**Commit the merge before you run it.** During an uncommitted merge the incoming
tip is not yet an ancestor of `HEAD`, so base resolution steps back to the *merge
base* — a commit that predates both sides — and the counter derived from it is
stale while looking entirely plausible. Observed live: it read base 28/45 while
`main` already held 30/47. The tool now refuses in that state rather than
answering the wrong question, so the sequence when resolving a conflict is:
resolve → commit the merge → refresh fingerprints → re-derive → `--write`.

**Take the base's side of a history conflict** (in the directory layout the
only textual conflict is two branches writing the same entry file, which is the
same state, so it is rare; a branch cut before the split meets the single
file as a modify/delete: take the deletion and
`agent_capability_store.py reset origin/main` for the history). Merging a base
that landed its own transaction conflicts here as a both-append: your side holds
the entry your `--write` appended, the base holds every entry up to its own tip,
and the two are not reconcilable line by line. `git checkout --theirs` is right,
and it does not discard your transaction — `updated_history_entries()` appends
the entry describing the **previous** manifest, so history never carries your
branch's own state to begin with. That state lives in
`docs/status/agent-capabilities.json`, which the re-derive regenerates
afterwards. Hand-merging the two runs instead produces a history whose tail is
not the protected base's entry, which is exactly what the append-only check
rejects.

Regenerate exactly once from final header bytes. Each `--write` appends a full
entry to `contract-history.json`, so editing the header again after a
successful `--write` leaves two entries for one logical change.

**`--write` is not idempotent, so never use it to *verify* a transaction.** A
second `--write` on an unchanged tree still appends a second history entry, and
it reports the same cheerful `wrote ...` line either way — so the check reads as
confirmation while it is the thing creating the defect. The reviewer then sees
`capability history is not append-only relative to the protected base` for a
transaction that was correct until it was checked. Verify with `--check`, which
writes nothing and answers the same question (`fresh; N keys and M public
headers checked`). If a verification `--write` already ran, do not try to prune
the entry by hand: reset the four generated artifacts to the protected base and
regenerate once.

Prove the append is single rather than assuming it. `git diff --numstat` showing
zero deletions is necessary but not sufficient — two appends are also
deletion-free. Compare entry counts:

```bash
python3 -c "
import json,subprocess
import sys; sys.path.insert(0,'tools/scripts'); from agent_capability_history import history_entries
import agent_capability_store as store
c=history_entries(store.load_history('.'))
b=history_entries(json.loads(store.text_at('.','origin/main',store.HISTORY_LEGACY)))
print('delta', len(c)-len(b), 'prefix-identical', c[:len(b)]==b)"
```

`--check`'s diagnostics go to **stderr**, not stdout. A script that scrapes the
expected/got fingerprint pairs from captured stdout alone silently sees nothing
and reports success.

### Publishing a capability on a NEW public header takes four coordinated edits

`--write` validates one precondition at a time and stops at the first failure,
so a new-header capability surfaces as four *unrelated-looking* errors in
sequence rather than one checklist. Make all four edits before running it:

1. **Catalog entry** — a `capability(...)` block in
   `agent_capability_catalog_<domain>.py`.
2. **Registry header ownership** — `"pulp/<domain>/<new>.hpp": "Pulp::<domain>",`
   in `agent_capability_registry.py`. Without it the error is
   `bindings[N] include has no covered public target owner`, which names the
   *binding* rather than the missing map entry — the message points away from
   the fix.
3. **Umbrella fingerprint** — adding the include to `<domain>.hpp` changes that
   umbrella's digest too. Record the new digest with `--accept-fingerprint
   <umbrella include>` when a binding names the umbrella, or update its
   `REVIEWED_HEADERS` value. The stale digest also appears in
   `tools/agent-capabilities/history/`; **do not edit those**, because history is
   append-only.
4. **Both counters** — `MANIFEST_REVISION` and `SURFACE_INVENTORY_VERSION`,
   reported as two separate errors.

### Reset the generated artifacts to the base BEFORE `--write`

`previous` is the **on-disk** `docs/status/agent-capabilities.json`, not the base
ref. So a tree where a previous `--write` partially succeeded, or where
`rederive` has reset some artifacts and not others, makes the gate compare
against a state that never existed. The symptom is a pair of contradictory
verdicts across consecutive runs on an unchanged diff:

```
agent-capabilities: INVALID: <key> changed without a contract_version increase
agent-capabilities: INVALID: new capability must start at contract version 1.0: <key>
```

Both cannot be true. Reading either as the real constraint sends you to invent a
version number. The fix is to make `previous` the base again and write once:

```sh
git checkout origin/main -- docs/status/agent-capabilities.json \
    test/test_agent_capability_compile.cpp
python3 tools/scripts/agent_capability_store.py reset origin/main
python3 tools/scripts/agent_capability_manifest.py --write
```

### Dropping `contract-history.json` is safe for a NEW capability, not for a changed one

Dropping the history change keeps a capability PR reviewable, and it
is correct when you are only *introducing* a capability. It is **wrong** on a
change that moves an existing capability's `contract_version`: `--check` reads
the history as its new-capability oracle, so without an entry the capability
reads as new on every subsequent run and `must start at contract version 1.0`
can never be satisfied — the version is then unbumpable.

Test it rather than assume: run `--check` with the snapshot retained and again
with it dropped. If the dropped run fails `must start at contract version 1.0`,
the snapshot is load-bearing for your change and has to ship.

One rule worth knowing before you reach for a version bump at all:
`_binding_identity` (`agent_capability_evolution.py`) excludes
`header_fingerprint`, and `bindings` is popped before the non-binding
comparison — so repointing a digest is NOT a contract change. Any edit to a
non-binding field such as `output_domain` IS, and the gate classifies every such
edit as breaking, so the MAJOR moves, never the minor.

### History stores prior snapshots; the current artifacts store the new contract

`agent_capability_rederive.py` first restores the generated manifest, surface and
history from the protected base, then calls `--write`. Its output can print the
write before the reset message because the subprocess output is flushed first;
that display order does not mean the reset happened last.

`updated_history_entries()` in `agent_capability_history.py` appends the
**previous** manifest/surface snapshot unless it is already the last entry. It
stores the current snapshot directly only for an empty/bootstrap history. The
new contract and header fingerprints belong in the current generated manifest
and surface; their absence from the last history entry is not a failed write.

After rederive, verify the protected history is an unchanged prefix, inspect
which prior snapshot was appended, and run `agent_capability_manifest.py --check`.
Do not blindly call `--write` again to put the current fingerprint in history:
that second call treats the just-generated artifacts as previous material and
adds an unnecessary current snapshot. A one-entry delta is expected when the
protected base's own snapshot was not already recorded, but check the material
rather than prescribing a count independently of the starting history.

`rederive.py` refuses while a merge is in progress when the incoming commit is
not the protected base. Commit the merge before deriving counters so the base
resolver cannot silently compare against an older merge base. The checker's
protected-base prefix and evolution rules remain authoritative; never repair
history by rewriting or deleting protected entries.

### A new `core/host` header is invisible until it is NAMED

`core/host/include/pulp/host` is **not** one of `PUBLIC_ROOTS`. Every other
domain is discovered by `rglob`, so a new public header there is fingerprinted
the moment it exists; a **host** header reaches the surface only if it is listed
by name in `REVIEWED_HOST_HEADERS` (`agent_capability_surface.py`), whose records
carry `REVIEWED_HOST_DOMAIN` (`host`).

The consequence is easy to miss because it reads as success: adding an installed
header under `core/host/include` leaves `--check` reporting `fresh`, since the
surface never saw it. The header ships public and unguarded, and a later byte
change to it trips nothing. **Add it to the tuple in the same slice that adds the
header.**

Product-neutral host catalog seams follow this same rule: classify the reusable
descriptor/factory machinery as host infrastructure and leave product-specific
Forge compatibility names and serialization in their existing authority.

The G-5 `control_index_nodes.hpp` factory header is a concrete case: name it in
`REVIEWED_HOST_HEADERS`, give it a reviewed `infrastructure` row with its byte
fingerprint, and map its installed compile target to `Pulp::host`. The signal
math it uses is a separate `control_math.hpp` infrastructure row with
`Pulp::signal`. Neither header advertises a new generator capability key.

Two further rules, both learned by getting them wrong:

* **A `REVIEWED_HEADERS` row cannot rescue an undiscovered header.**
  `discover_headers()` builds the `current` map first, and `REVIEWED_HEADERS` is
  validated *against* that map, so a row for a host header missing from the tuple
  fails `reviewed public header is missing` rather than registering it. Name it in
  the tuple first; only then does a row (or a catalog binding) resolve.
* **Do not rglob the host root to avoid naming things.** Every host header would
  surface at once, each then failing as an unclassified public header until
  someone gave it a disposition. The tuple is deliberate, not an oversight.

If the header is bound by a capability in a catalog module, it needs no reviewed
row at all — see the next section.

### A catalog-bound header must NOT also get a `REVIEWED_HEADERS` row

A header named by a `binding(...)` in a catalog is already a capability
entrypoint. Adding a `capability_support` row for it in `REVIEWED_HEADERS` fails
with `headers cannot be both capability entrypoints and separately reviewed`,
and that failure arrives from `rederive.py` as a *surface* problem, which reads
like a fingerprint issue rather than a duplicate-registration one.

For a new kernel header, `REVIEWED_MINIMAL_TARGETS` is the only registry edit it
needs. `REVIEWED_HEADERS` rows are for headers that no catalog binds: shared
vocabulary headers (whose `capability_keys` list names the kernels expressed
over them) and `infrastructure` headers such as a private `detail/` helper,
which bind no key of their own.

### `header_fingerprint` IS the SHA-256 of the header file's bytes

The surface document says so itself — `"fingerprint_algorithm":
"sha256-file-bytes"` — and every one of the 453 declared fingerprints agrees
with the file on disk:

```python
import json, hashlib, pathlib
import sys; sys.path.insert(0, 'tools/scripts'); import agent_capability_store as store
d = store.load_surface('.')
differ = [r['source'] for r in d['headers']
          if 'sha256:' + hashlib.sha256(pathlib.Path(r['source']).read_bytes()).hexdigest()
          != r['fingerprint']]
print(len(d['headers']), 'headers,', len(differ), 'differ')   # 453 headers, 0 differ
```

The only real difference is the `sha256:` prefix the declared value carries and
bare `shasum` output does not — which is what makes the two look unequal at a
glance. Corrupt one declared value and the same loop reports it, so a clean run
is a measurement rather than a tautology.

An earlier revision of this section claimed the two "legitimately differ" and
told you not to reconcile them by hashing the file. That was wrong, and it is
the expensive kind of wrong: it reads as permission to paper over a genuine
mismatch, when a mismatch means the header moved and the surface did not.

### `--write` cannot fix a fingerprint — it is authored, not generated

A binding header's fingerprint is declared once, in
`tools/agent-capabilities/fingerprints/<include>.json`; `--write` copies it into
the header's surface record. Regeneration checks it; it does not author it. So
after reviewing a changed public capability header:

1. `python3 tools/scripts/agent_capability_manifest.py --accept-fingerprint <include>`
   (it measures the header and writes the fragment, naming the old digest),
2. `--write` to refresh the surface record and snapshot,
3. leave `SURFACE_INVENTORY_VERSION` alone; the change is pending until the
   version-at-land bump assigns it,
4. re-run `--check` and confirm it reports `fresh`.

### After merging main into a branch

A merge that conflicts in the generated surface and fingerprint files must not
be resolved by taking one side of the whole merge. Run
`tools/scripts/regen_agent_capability_after_merge.py`: it takes main's side for
those two generated trees only, refuses while the merge is uncommitted, then
accepts each fingerprint `--check` reports as changed, runs `--write` and
`--check`, and fails when the branch diff against `origin/main` is empty or
shrank (`--previous-head <sha>`). See the `ci` skill for the full sequence.

### The fingerprint lives in THREE places, and `--write` adds a fourth file

The recipe above names two. A third holds the value the checker actually
compares against: the `fingerprint` field of the header's row in
`REVIEWED_HEADERS` in `tools/scripts/agent_capability_registry.py`. Updating
only the surface document leaves `--write` and `--check` both reporting the
same mismatch with the old digest, which reads as "regeneration is broken"
rather than "one more literal to edit". Grep the old digest across
`tools/` and `docs/` and replace every hit.

`--write` then also appends a manifest snapshot to
`tools/agent-capabilities/contract-history.json`, recording the (`manifest_revision`, `inventory_version`) pair. That append is
not required for freshness: `--check` reports `fresh` on the three-file edit
alone, so discard the history hunk unless the change is one whose lineage the
history is meant to carry. Confirm with `--check` rather than assuming either
way.

### An infrastructure header has no `--accept-fingerprint` path

`--accept-fingerprint <include>` refuses a header whose `REVIEWED_HEADERS` row
is `disposition: infrastructure` with empty `capability_keys`, printing "no
capability binding names <include>; add the binding first". Do not add a
binding to get past it. Even a comment-only edit to such a header (for example
`pulp/host/signal_graph_subgraph.hpp`) is refreshed by hand: replace the old
digest in the registry row and in
`docs/status/agent-capability-surface/headers/<include>.json`, then run
`--check`. Both files are mapped to this skill, so the edit also needs a
SKILL.md touch or a `Skill-Update:` trailer.

When a public audio header changes its lifetime or callback contract, refresh the mapped surface ledger and registry together, then add a regression test for the callback boundary before running the manifest check.

### Adding a function to an existing capability header costs NO contract bump

A binding's identity is `(role, kind, include, qualified_name, target,
availability)`. **`header_fingerprint` is not a component**, and it does not
appear in the capability row at all — it lives only in the surface document,
versioned on its own `SURFACE_INVENTORY_VERSION` axis. So a pure header-bytes
change is a *surface-axis* event that is invisible to every capability contract
payload.

Two agents independently reasoned "fingerprint ∈ bindings ∈ contract_payload,
therefore this needs a version bump," each having verified `_binding_identity`
(which legitimately excludes the fingerprint) and let that stand in for
checking the snapshot's actual binding shape one level down. The generator
rejected it with `contract_version changed without a contract change`. If you
are adding a function to a header that already backs a capability, expect the
existing key to stay at its current version and the change to be absorbed by
the two counters.

## Audio focus header review

`pulp/audio/audio_focus.hpp` is reviewed infrastructure without capability keys. A token carries both
its id and a shared active flag. When reviewing a change to it, check that every move transfers both:
a token that keeps only the id still unsubscribes, but no longer stops a callback already copied for
delivery.

## Two capabilities can pin the SAME header fingerprint

`--write` / `--check` verify each binding header's reviewed fingerprint
(`tools/agent-capabilities/fingerprints/<include>.json`) against the file's real
bytes, and several capabilities may bind into one header. Adding a
second entry point to an existing header therefore breaks the FIRST capability's
fingerprint too, and the failure names the header rather than the capability, so
it is easy to scope the fix too narrowly:

```
capability bindings disagree on fingerprint: pulp/signal/fir_design.hpp
public header fingerprint changed: pulp/signal/fir_design.hpp; expected <old>, got <new>
```

Refresh EVERY binding that pins that header, not only the one you added. Compute
the value from the post-edit bytes:

```sh
python3 -c "import hashlib;print('sha256:'+hashlib.sha256(open('<header>','rb').read()).hexdigest())"
```

Then run `tools/scripts/agent_capability_rederive.py`. It decides the counters
LAST and refuses to run while the surface has unresolved problems, saying so
explicitly. That ordering is deliberate: fix fingerprints first, derive counters
second. Never hand-edit `manifest_revision` / `inventory_version` in the
generated JSON; they are projected from source constants and are regenerated.

## Editing a frozen `legacy_unreviewed` header is a capability transaction

Any edit to a public header sitting in the frozen legacy bucket fails
`--write`/`--check` with `public header fingerprint changed`, and you cannot fix
it by updating the fingerprint in
`tools/agent-capabilities/legacy-unreviewed-baseline.json`: the next error is
`legacy baseline digest changed; the frozen legacy_unreviewed set may only shrink
through explicit reviewed classifications`. That is deliberate. The frozen set is
content-pinned so headers in it cannot be edited silently.

The sanctioned path is to classify the header OUT of the bucket. That takes two
edits, and **the baseline file is not one of them**:

1. add it to `REVIEWED_HEADERS` in `tools/scripts/agent_capability_registry.py`
   with its NEW fingerprint, a disposition, and a rationale; then
2. run `python3 tools/scripts/agent_capability_rederive.py`, not a hand-edit, to
   move the counters. Editing `manifest_revision` / `inventory_version` directly
   in the generated JSON does nothing: they are projected from
   `MANIFEST_REVISION` / `SURFACE_INVENTORY_VERSION` constants, so `--write`
   regenerates them and still reports `changed without a revision increase`.

**Do NOT delete the entry from the baseline, decrement `frozen_count`, recompute
`entries_digest`, or touch `FROZEN_LEGACY_COUNT` / `FROZEN_LEGACY_DIGEST`.** The
declaration alone satisfies the fingerprint check; the surface document derives
each header's disposition from `REVIEWED_HEADERS` first, so a declared header
stops being counted as legacy without the snapshot changing at all. Editing those
pinned constants to make a PR pass removes the deliberate guard — see "A header
in the frozen legacy baseline does NOT require unfreezing anything" below, which
is the authoritative statement. Afterwards confirm the baseline file has no diff
and its entry count is unchanged; `--check` should report `fresh`, and the
surface's `legacy_unreviewed` count should have dropped by exactly the number of
headers you declared.

Only classify a header when the classification is already defensible from a
written decision, and only when the edit that tripped the gate is load-bearing
for the change (the triage in that later section). Inventing a classification to
unblock an incidental edit converts a safety gate into paperwork.

## A portability fix to a frozen header classifies as `infrastructure`, not a capability

The triage above asks whether your capability actually needs the header to
change. Sometimes the header change *is* the whole change: a public header can
be unbuildable on a platform and the fix has to land in it. `simd_buffer.hpp`
wrapped C11 `aligned_alloc`, which Bionic does not provide below Android API 26,
so every Android build of anything including it failed to compile.

That still trips the frozen-baseline gate, and it still resolves by declaring
the header in `REVIEWED_HEADERS` — but declare it honestly:

- `"disposition": "infrastructure"` with `"capability_keys": []`. The edit
  changed no consumer contract, so there is no capability to claim. Inventing
  one to look tidier would assert a binding nothing offers.
- Say in the rationale that the branch is a portability detail of the primitive
  rather than a change to the surface it presents, so a later reader is not left
  guessing whether the allocator's behavior moved.
- It is a byte-level fingerprint refresh, so revert the `contract-history.json`
  snapshot per the guidance above and keep the three-file change.

Confirm the same post-conditions as any classification: the baseline file has no
diff, its entry count is unchanged, `--check` reports `fresh`, and the surface's
`legacy_unreviewed` count dropped by exactly one.

**Measure `--write`'s exit status unpiped.** On a frozen header it prints
`INVALID: public header fingerprint changed` and exits 1, exactly as documented
above — but `--write | tail` reports `tail`'s status instead, which reads as a
silent success and invites the wrong conclusion that the generator accepted the
edit.

## The rederive self-test dirties the checkout for its whole run

`test_agent_capability_rederive.py` and `test_agent_capability_manifest.py` both
rewrite tracked files in place — including `tools/scripts/agent_capability_manifest.py`
itself — and restore them in a `finally`. Between the write and the restore the
repository is dirty *by construction*, and under `-j` contention that window is
the test's entire runtime rather than the fraction of a second it looks like.

That is why these tests hold `RESOURCE_LOCK agent-capability-manifest-source`.
The lock is not about the two tests colliding with each other; it is about
excluding anything that **observes** repository-wide state, which today includes
a CLI contract asserting the source tree is pristine. When you add a test here
that writes a tracked file, put it in that lock group. When you add one elsewhere
that reads global tree state, put it there too.

Declare `PROCESSORS` on anything in this family. The manifest self-test already
does; a sibling that omits it lets ctest schedule eight more tests alongside it,
which is how a test that runs in under twenty seconds locally reaches the
inherited 120s timeout on a loaded runner. Declaring the real cost is scheduling
accuracy, not a loosened budget.

## A same-size constant edit can be masked by a stale `__pycache__`

`FROZEN_LEGACY_COUNT = 338` to `337`, and one 64-hex digest to another, both
leave the source file byte size UNCHANGED. CPython invalidates bytecode on
`(source mtime, source size)`, so a `.pyc` written moments earlier can survive an
edit that changed neither, and the interpreter keeps executing the OLD constant.

The symptom is a contradiction that looks impossible: `python3
tools/scripts/agent_capability_manifest.py --check` prints `fresh`, while the
identical `agent-capability-manifest-check` ctest fails against the pre-edit
value. The two ran DIFFERENT interpreters (`ctest` uses the CMake-resolved
`Python3_EXECUTABLE`, often a specific `python3.N`), each with its own
`cpython-3N.pyc`, and only one cache was stale.

Before believing either result, reproduce with the interpreter the test actually
uses:

```sh
PY=$(grep -m1 "Python3_EXECUTABLE:" build/CMakeCache.txt | cut -d= -f2)
"$PY" tools/scripts/agent_capability_manifest.py --check
```

and clear the caches when a constant edit did not change file size:

```sh
find tools -name __pycache__ -type d -exec rm -rf {} +
```
## A STALE verdict on a tree you did not touch is a base problem, not a you problem

If `--check` reports these on a clean checkout whose diff touches no capability
file, stop and look at the base before touching anything:

```
agent-capabilities: STALE: capability history is not append-only relative to the protected base
agent-capabilities: STALE: manifest changed without a manifest_revision increase
agent-capabilities: STALE: public surface changed without an inventory_version increase
```

The check is not wrong — it is answering correctly against the wrong reference.
The protected base **must be an ancestor of the commit under validation**, or
"append-only relative to the base" is ill-posed: measured against a tip that
carries commits your branch does not have, every correct branch looks
non-append-only.

Naming a moving ref makes that routine. The build hosts run ~134 worktrees off
one shared `.git`, so a `git fetch` in **any** sibling advances `origin/main`
for all of them — mid-validation included, with your session issuing no fetch.
`_resolve_local_base` therefore checks ancestry and steps back to the merge-base
when the ref has moved past you. The merge-base does not move when the tip
advances, which is what makes the verdict reproducible.

Two consequences worth knowing:

* **Re-running does not help.** The tip keeps moving, so the failure reproduces
  and reads like a real defect. It is the failure mode most likely to send you
  editing correct generated files.
* **"Don't fetch during a validation" cannot fix it** and is not the rule. The
  ref was observed moving with the validating session issuing no fetch at all;
  discipline is blind to peers sharing the `.git`.

To pin the base explicitly — for a bisect, or to reproduce a CI verdict exactly:

```sh
PULP_AGENT_CAPABILITY_BASE_REF=<sha> python3 tools/scripts/agent_capability_manifest.py --check
```

That path is deliberately literal: an explicit ref is used as given, without the
ancestry fallback.

## `gates.sh` runs one check the capability transaction never mentions: the exposure ledger

The inverse of the section below is also true and catches people going the other
way. While an `agent_capability_catalog_*.py` file is an *exclusively owned* path
in `docs/status/sequencer-exposure`, adding a `capability(...)` block to it makes
`gates.sh` fail with

    transition: sequencer-owned changed path is not covered by an added or
    materially changed pending row: tools/scripts/agent_capability_catalog_<domain>.py

Nothing in `agent_capability_manifest.py --check` predicts this — it reports
`fresh` while the push is still blocked — and the four-edit checklist below is
silent about it because the fifth edit lives in a different gate entirely. The
fix is a **new** `pending` row under `docs/status/sequencer-exposure/rows/`
owning that catalog file and its own row file; an existing row that already owns
the path does not satisfy the transition rule. A capability published on an
installed header fills `installed_sdk` and `design_time_agent_manifest` as
`exposed` and the three timeline surfaces as `not_applicable`; measure
`installed_sdk` against the per-subsystem `install(DIRECTORY …)` loop in
`tools/cmake/PulpInstallRules.cmake` rather than assuming it.

**Do not generalise that to "every catalog is watched" — most are not, and the
owner count is what decides.** `_exclusively_owned_paths` in
`tools/scripts/sequencer_exposure_check.py` watches a path only while *exactly
one* row or tombstone declares it, in **both** the base and the resulting ledger
state. Zero owners is not watched, and two or more are shared by construction and
are not watched either. So the recorded fix is self-limiting: the row added to
satisfy the gate is another owner, and once a catalog has two, the next
`capability(...)` block added to it passes this gate silently. Measured on this
tree, only `agent_capability_catalog_performance.py` is watched at all;
`agent_capability_catalog_timing.py` already carried two owners before this row
existed, and `foundations`/`signal` carry none.

Count the owners of the file you are about to touch, and **count them through the
checker's own loader**. A glob over `docs/status/sequencer-exposure/rows/*.json`
gives the wrong answer three ways: one file can carry several rows, released rows
do not all live there, and tombstones declare `owned_paths` too. `_declared_owners`
is the authority:

```sh
python3 - <<'EOF'
import pathlib, sys
sys.path.insert(0, "tools/scripts")
import sequencer_exposure_check as check
root = pathlib.Path(".").resolve()
ledger = check.load_ledger_from_worktree(root)
owners = check._declared_owners(ledger[0] if isinstance(ledger, tuple) else ledger)
for path in sorted(p for p in owners if "agent_capability_catalog_" in p):
    print(len(owners[path]), path, sorted(owners[path]))
EOF
```

A catalog printing `1` is watched by this gate; `0`, or `2` and up, is not.

## A new core module is a release-surface change in five places

Adding a library under `core/` that the SDK installs (as `core/dataplane` did)
is not finished when `PULP_SDK_TARGETS` and `_pulp_sdk_header_subsystems` in
`tools/cmake/PulpInstallRules.cmake` name it. Each of these fails separately,
and only some of them run in `gates.sh`:

- `tools/scripts/release_product_matrix.json` `pulp_library_stems`
  (`test_release_artifact_contents.py`);
- `docs/doxygen/Doxyfile` `INPUT` (`doxygen_installed_header_check.py`);
- `codecov.yml` components and `ci/coverage-surfaces.yaml` component sets
  (`test_codecov_config.py`, `test_coverage_surface_contract.py`);
- `docs/status/consumption-profiles.json`, regenerated for every profile this
  host can configure with `python3 tools/scripts/census_profiles.py --write`
  (one configure-only tree per feature set; a single tree's
  `consumption_census.py --write` refreshes only its own profile);
- `docs/status/modules.yaml` and `docs/reference/modules.md`. A package
  outside `core/` (`integrations/pulp-native`) gives its entry a `path:`
  (`path: integrations/pulp-native`); without one, `tools/check-docs.sh`
  looks for `core/<name>/` and fails. `modules_yaml_dirs_check.py` owns that
  rule and accepts only paths under `core/` or `integrations/`.

`docs/status/consumption-profiles.json` is a serialized hotspot: the commit
that regenerates it needs a `Serialized-Hotspot:
docs/status/consumption-profiles.json reason="..."` line, or
`hotspot-edit-guard` ejects the PR in the merge queue. Regenerate it from the
gate profile (the configure with `external/vst3sdk`, `external/AudioUnitSDK` and
`npm ci` in `tools/import-design/jsx-runtime`): a plainer configure writes a
different profile, and `consumption-census-drift` still reports the new target
missing from the gate's.

Keep one include root per module. The Doxygen parity check accepts a second
public install root only by name, so a module that installs `audio/include`
beside `include` fails it. The same holds for a package outside `core/`
(`integrations/pulp-native/include`): name its root in
`doxygen_installed_header_check.py` and add it to the Doxyfile `INPUT`, or the
check reports "unsupported independent public-header install authority".

## `gates.sh` does NOT run the capability check — adding a public header passes pre-push and fails in CI

The pre-push gates cover skill-sync, version-bump, compat, deps and friends. They do **not**
run `agent_capability_manifest.py --check`. So a change that adds a header under a covered
root, or edits an existing one, sails through `gates.sh: all gates pass` and then fails CI on
`agent-capability-manifest-check` / `-selftest`.

Adding one new DSP header produces two failures, not one:

    unclassified public header: pulp/signal/<new>.hpp
    public header fingerprint changed: pulp/signal/signal.hpp   <- the umbrella include

The umbrella one is the easiest to miss: adding `#include <pulp/signal/foo.hpp>` to
`signal.hpp` changes *that* header's bytes too.

**Run `python3 tools/scripts/agent_capability_manifest.py --check` yourself before pushing any
change under `core/*/include/`.** Gates passing is not evidence here.

Classify honestly: a reusable bounded surface that is not an advertised generator claim takes
`infrastructure` with empty `capability_keys` and a durable rationale. Do not manufacture a
capability row to clear the gate; a capability row is a consumer contract with typed bindings
and operational probes.

**A header in the frozen legacy baseline does NOT require unfreezing anything.**
`tools/agent-capabilities/legacy-unreviewed-baseline.json` snapshots the public headers that
predate classification, guarded by `FROZEN_LEGACY_DIGEST` and `FROZEN_LEGACY_COUNT` in
`tools/scripts/agent_capability_surface.py`. Changing one fails with `public header fingerprint
changed`, which reads like it demands editing those pinned constants — it does not, and editing
them to make one PR pass would be removing a deliberate guard. Declaring the header in
`agent_capability_registry.py`, as a capability or as an `infrastructure` disposition, satisfies
the fingerprint check on its own; the baseline file, its entry count, and its digest all stay
untouched. Confirm afterwards that the baseline entry count is unchanged and the manifest
self-tests still pass.

**Ask the prior question first: does your capability actually need that header to change?**
Both this section and the recorded precedents jump straight to *how* to classify a frozen
header, which quietly assumes the edit to it is load-bearing. Often it is not. A cell that adds
a new processor and, while it is in there, refactors three existing processors onto a shared
kernel will trip this gate on headers its capability never touches — and the whole gate
disappears if the refactor is dropped.

So triage the edit before classifying the header:

- **Incidental to the capability** (a dedup, a comment, a rename, an ordering tidy) — revert it
  and shrink the cell. Nothing about the new capability depends on it, the frozen baseline stays
  out of the change entirely, and the diff shrinks to what a reviewer can actually check.
- **Required by the capability** — declare the header. The recorded example is
  `frequency_response.hpp` templated over `SampleType` so the `_64` variants could compute a
  response without narrowing: reverting it would have shipped those variants with no response
  inspection, so there was no smaller correct slice.

The asymmetry is what makes this worth doing in that order. Reverting an incidental edit costs
one `git checkout origin/main -- <header>`. Declaring a header is permanent: it converts an
unreviewed legacy header into a reviewed contract the repo then owns, decided as a side effect
of a cleanup rather than on its own merits. If the dedup is worth having, it is worth its own
change, where the classification is the subject of review instead of collateral.

When you do revert, prune whatever the reverted call sites were the only users of. A shared
helper introduced for three call sites that no longer exist is dead public surface, and it
enlarges the very fingerprint you are trying to keep small.

### Keep platform-only overloads out of the portable vocabulary cap

The compatibility vocabulary intentionally publishes a bounded method list per type. A
conditional platform implementation overload can therefore crowd out a portable API even
though the public header still contains both. When adding such an overload, exclude its
platform-only signature from the generator-facing compatibility projection and add a
regression that asserts both sides: the portable method remains advertised and the conditional
implementation signature is absent. Do not raise the global method cap to hide this local
classification error.

### `SURFACE_INVENTORY_VERSION` is a shared ledger too — pick it by survey, not by increment

Every branch that moves a public header has to raise it, so concurrent branches
contend for the same integer. The obvious move — read main's value and add one —
is wrong whenever anyone else is mid-flight, and it fails in the quietest
possible way: two branches that both write the same number produce *identical*
text, so git finds nothing to conflict on and both auto-merge clean. The
collision surfaces later, at the merge commit, as an inventory version that did
not actually increase over the branch that landed first.

Choose `max(all live branches) + 1`, not `main + 1`:

```sh
git for-each-ref --format='%(refname)' refs/remotes/origin \
  | grep -v -- '--help\|/HEAD$' > /tmp/refs.txt
xargs -n 300 sh -c \
  'git grep -h "^SURFACE_INVENTORY_VERSION" "$@" -- tools/scripts/agent_capability_manifest.py' _ \
  < /tmp/refs.txt | grep -o '[0-9][0-9]*$' | sort -n | uniq -c | tail
```

Two details that are load-bearing, because getting either wrong returns an empty
result rather than an error — and an empty survey reads exactly like "nobody
holds a number", which is the answer that makes you collide:

- **The refs must land in revision position, before `--`.** Anything after `--`
  is a pathspec, so `git grep PATTERN -- path ref1 ref2` searches no revisions
  and matches nothing.
- **macOS `xargs` has no `-a`.** `xargs -a file …` aborts with `invalid option`;
  redirect the file in with `<` instead. BSD and GNU differ here and the BSD
  failure is easy to miss inside a pipeline.

So pair the survey with a control that must return non-zero — `git grep` the
same constant on `origin/main` alone, which is known to carry it. If the control
is silent the instrument is broken and the survey proved nothing. A gap in the
observed numbers is not an invitation to fill it: prefer one above the maximum,
since a gap usually means that branch already landed or was deleted.

### `test_signal_no_exceptions.cpp` is a shared ledger — three hazards, not two

Nearly every signal capability appends to it, and it assigns a **unique non-zero exit code per
checked capability** so each failure is identifiable from the status alone. Cells prepared in
parallel therefore collide in it constantly. Two hazards are well known; the third is not, and
it defeats the checks for the other two.

1. **Duplicate exit codes.** Two cells both append above the same remembered maximum and take
   the same numbers. Compiles fine, both pass in isolation, and two distinct failures become
   indistinguishable. Only a duplicate-code scan finds it.
2. **Duplicate capability blocks.** Rebuilding the file from main's canonical version and
   appending your block is the right resolution, but a cell with more than one commit touching
   the file re-adds what the resolution already appended. This one is usually loud
   (`redefinition of ...`).
3. **Two statements sharing a line.** A resolution can leave a declaration on the same line as
   the preceding `return`:

   ```cpp
   if (!(formants.configure(recipe) == FormantConfigureStatus::configured))
       return 29;    pulp::signal::ParallelDynamicsMixer parallel_dynamics;
   if (!parallel_dynamics.prepare(8u, 16u))
       return 31;
   ```

   This compiles, and it is *reachable* — the `if` body is only the return, so the declaration
   still executes — so no test can see it and neither the duplicate-code nor the
   duplicate-block check fires. Both of those are **line-oriented**, and two statements on one
   line is precisely the shape that slips past them. Observed on a published PR in 2026-08.

   It is not a correctness bug today, which is why it survives review; it is a latent one. The
   same shape with a guarded early return (`if (cond) return N; Type x;` inside a block that
   can be taken) silently skips the declaration and every check after it, and the capability's
   proof quietly stops running while the binary still exits 0.

**So do not hand-resolve this file.** Rebuild it from `git show origin/main:` and re-append your
block programmatically, which removes all three by construction — that is how the line-sharing
defect above was removed, as a side effect of the correct procedure rather than by spotting it.
Then verify all three: no non-zero code repeats, each capability block appears exactly once, and
no line carries two statements.

Extract codes from every return form, including ternaries (`return c ? 0 : N;`) — a naive
`grep -oE "return [0-9]+;"` misses those and manufactures phantom collisions.

For A3 v2 terminal acceptance, never treat receipt fields as publication or trace proof. The verifier must derive protected `main`, the canonical receipt blob, required check identities/results, and artifact digests live, then replay the pinned analyzer over the exact trace bytes.

## Graduating a frozen legacy header: add to the registry, never restamp the baseline

Editing the bytes of a header carried in
`tools/agent-capabilities/legacy-unreviewed-baseline.json` fails the check with
`public header fingerprint changed`. The baseline is pinned twice over —
`FROZEN_LEGACY_COUNT` and `FROZEN_LEGACY_DIGEST` in
`agent_capability_surface.py` — so editing that file to match is the laundering
the pin exists to prevent, and it fails anyway.

The supported move is to **graduate** the header: add an entry to
`REVIEWED_HEADERS` in `agent_capability_registry.py` with the header's new
fingerprint, a `disposition` (`infrastructure` when it binds no capability of
its own), and a rationale. `build_surface_document` consults `reviewed` **before**
`baseline_entries`, so the baseline row is simply never reached — leave that file
byte-identical. The frozen count stays 337 and its digest stays valid.

### The version bump compares against the snapshot on disk, not against main

`SURFACE_INVENTORY_VERSION` must increase relative to
`docs/status/agent-capability-surface.json` **as it currently sits in the working
tree** — which your own previous `--write` already moved. So a second round of
source edits (a `format_changed.sh` reflow is enough, since it changes the
header's bytes and therefore its fingerprint) makes `--write` exit 1 with
`public surface changed without an inventory_version increase`, even though you
already bumped. Bumping again burns a second published identity for one change.

Reset the snapshot to the base and write once instead:

```sh
python3 tools/scripts/agent_capability_store.py reset origin/main
python3 tools/scripts/agent_capability_manifest.py --write
```

Corollary: run `format_changed.sh` **before** deriving the fingerprint, or
re-derive after it. A fingerprint pasted from a pre-format read is stale.

### Pick the version above every branch in flight, not above main

Identical bumps on two branches merge cleanly and silently reuse one published
identity, so incrementing main's value is not enough. Survey the remote branches
first — and note that in zsh a `"$ref:tools/..."` expansion applies the `:t`
history modifier and silently mangles the path, so the survey loop returns
nothing while looking like a clean negative. Drive it from Python, or verify the
loop against a ref you know carries the constant:

```sh
python3 - <<'EOF'
import subprocess, re
refs = subprocess.run(["git","for-each-ref","--sort=-committerdate",
                       "--format=%(refname)","refs/remotes/origin","--count=250"],
                      capture_output=True, text=True).stdout.split()
seen = {}
for ref in refs:
    r = subprocess.run(["git","show",f"{ref}:tools/scripts/agent_capability_manifest.py"],
                       capture_output=True, text=True)
    m = re.search(r"^SURFACE_INVENTORY_VERSION\s*=\s*(\d+)", r.stdout, re.M) if not r.returncode else None
    if m: seen[ref] = int(m.group(1))
assert seen, "instrument dead - no branch yielded the constant"
print("branches read:", len(seen), "max:", max(seen.values()))
EOF
```

## `PulpInstallRules.cmake` fires this gate for reasons that have nothing to do with capabilities

The skill-path map ties this skill to `tools/cmake/PulpInstallRules.cmake`,
which is right — that file decides what reaches the SDK, and a new public
header arriving there is squarely this skill's business.

But the same file also carries the SDK's *non-header* payload: CMake modules,
plist templates, catalogs. Adding a file there because an app-bundling feature
needs to ship a template trips this gate with nothing to classify.

Both outcomes are legitimate; say which one you are in rather than reaching for
the bypass trailer by reflex:

- **New public headers under a covered root** — classify them, and re-read the
  `PUBLIC_ROOTS` note above before trusting a green `--check`.
- **Non-header SDK payload only** — no capability surface changed, and the
  honest record is a line in this skill saying so, not a `Skill-Update: skip`.
  A note costs the same as the trailer and leaves the next person something to
  read.

- **Install options on an existing payload** (for example the bundled Vellum
  SDK's `DIRECTORY_PERMISSIONS`, pinned to 0755 so install provenance's mode
  policy holds under any umask) change no installed name, so nothing is
  classified.

- **Runtime pins** are SDK metadata. `pulp-sdk-install-dependencies` builds
  `pulp-runtime-pins` so a fresh build produces `share/pulp/runtime-pins.json`
  before installation. The target belongs in the build aggregate. The
  capability manifest describes public APIs and needs no entry for these pins.

- **A source file that an installed CMake module compiles** has no entry in the
  capability manifest, but it must be in the install rule. `FindSkia.cmake`
  compiles `windows_std_exceptions.cpp` in the consumer's own build, so the file
  is installed next to the module. Without it, Pulp itself builds and every
  Windows consumer of the SDK fails.

- **A new archive over headers that were already installed** — splitting a
  target (for example `pulp-gpu-device` and the INTERFACE `pulp-gpu-device-api`
  carved out of `pulp-render`, over the same `core/render/include`) adds no
  capability surface, so there is nothing to classify. The new archive stem
  still goes into `release_product_matrix.json` in the same change:
  `test_installed_sdk_archives_match_release_matrix` compares
  `PULP_SDK_TARGETS` minus INTERFACE targets against that list, so an INTERFACE
  target needs no stem and a STATIC one does. `pulp-gpu-compute` is the same
  case: an INTERFACE target over `pulp-gpu-device` that carries the provider
  requirements `pulp-render` exports, so compute and diagnostics consumers link
  it instead of the 2D renderer. It is in `PULP_SDK_TARGETS`, because an
  exported target that links it needs it in the export set.

- **Removing a non-header runtime artifact** — dropping an
  `install(IMPORTED_RUNTIME_ARTIFACTS …)` block, such as the retired Vellum
  D15 GPU-audio provider dylib and its notice files, takes no header out of
  any covered root, so no capability surface changes. Check that no
  `PULP_SDK_TARGETS` entry or release-matrix stem named the artifact; the
  provider was never one, so neither list moves.

- **CMake modules a public command includes**: `PulpThirdPartyNotices.cmake`
  (behind `pulp_add_plugin()` and `pulp_add_notice_manifest()`) and the
  `PulpConsumerClosure.cmake` it uses to walk an installed consumer's closure
  are non-header payload. No covered root changes. The one runtime dependency
  is the `share/pulp/notices/` tree the configure generates: it is installed
  `OPTIONAL`, and `PulpConfig.cmake` only registers it when the file exists, so
  an SDK built without Python 3 still configures consumers.

- **The source-install provenance stamp**: `PulpStampSourceInstall.cmake.in`
  resolves the source commit and dirty state when the SDK is installed, not when
  it was configured, so an incremental build and install after new commits
  names the commit its binaries came from. It writes provenance JSON only; no
  header or covered root changes.

- **The Vellum-backed UI target names**: `PulpVellumUiCompat.cmake` (installed
  from `integrations/pulp-vellum/cmake/`, because `core_vellum_direction.py`
  rejects `Vellum::` target names under `tools/cmake`) defines
  `Pulp::view|canvas|render|design-import|view-audio|view-tooling` as INTERFACE IMPORTED
  targets over Vellum's mirror targets (`view-audio` over `Pulp::vellum-audio`,
  `view-tooling` over `Pulp::vellum`, the view-free `Pulp::editor-bridge`
  (EditorBridge's dispatch core, built from `core/editor_bridge` so it survives
  without `core/view`; its header installs as `pulp/view/editor_bridge.hpp`
  through the `editor_bridge` header subsystem) and the view layer's inspector
  and screenshot surfaces), only in an SDK configured with
  `PULP_SDK_UI_FROM_VELLUM` (off until Pulp's UI libraries are removed).
  `PULP_UI_FROM_VELLUM_IN_TREE` reuses the same mapping inside the source tree
  (`PulpVellumUiInTree.cmake`), where the package names are aliases of in-tree
  targets: GPU-owner marks go on an alias's real target, and the install rules
  drop the skipped directories' targets and headers. With the GPU on, `core/render` keeps `pulp-gpu-device`, `pulp-gpu-compute` and the diagnostics and leaves out only the `pulp-render` target (its headers still install whole). The install rules
  record `PULP_SDK_UI_FROM_VELLUM` ON for such a tree, so `cmake --install` of it
  is a Vellum-mode SDK. They also leave out of the export set every target on
  `PULP_VELLUM_IN_TREE_UNBUILT_TARGETS` and every target that depends on one,
  and refuse, once the tree is configured, any exported target the mode left
  out of `all`; the design importer's installs are skipped in the mode too.
  The install also removes the headers of the parts that are not ported
  (`PULP_VELLUM_IN_TREE_SDK_DROPPED_HEADERS`). That runs as an `install(CODE)`
  step deferred to the end of the top-level directory, because the canonical
  header install loop must stay the one `doxygen_installed_header_check.py`
  accepts. Entries of those `|`-separated lists must never contain a
  semicolon: it splits the entry, and the smoke then reports a phantom name.
  The bundled Vellum's provenance is computed when installing, from the copy:
  `bundle_vellum_sdk.py` writes `pulp-sdk-manifest.txt` (schema v2: a sha256
  per file of the whole release archive, sdk/ and the Vellum CLI and tooling
  beside it) beside its digest marker. The install copies sdk/ and then, through
  `PulpVellumSdkInstallArchive.cmake`, the other top-level entries the manifest
  records, so the SDK carries a runnable `vellum_cli.py` the way a release does;
  only a copy that matches the manifest file for file is recorded as a verified
  release. A v1 (sdk-only) manifest is treated as not staged and restaged. Never trust the marker text alone; it
  is a plain file anyone can write. The install steps are `install(SCRIPT)`
  files, not `install(CODE)` with `include()`, because the Doxygen header check
  allows only two `include()` calls in PulpInstallRules.cmake.
  Never
  key that off one name's absence: a GPU-off or design-import-off bridge SDK
  lacks `Pulp::render` or `Pulp::design-import` while still shipping Pulp's own
  view. It installs no header and adds no archive, so no covered root
  or release-matrix stem moves. The headers consumers reach through those names
  are Vellum's (`vellum/...`), whose surface Vellum owns; note that the installed
  mirror refuses `vellum/render/gpu_surface.hpp` and `skia_surface.hpp` with an
  `#error`, so a probe or test reaching `Pulp::render` must use a supported
  render header such as `render/texture_atlas.hpp`. Before the flag turns on:
  a Vellum `Pulp::view` beside `Pulp::gpu-*` loads two GPU stacks,
  `view-audio`/`view-tooling` have no mirror target, and PulpUtils/PulpReload/PulpJsBytecode/PulpPluginFormats branch on
  `TARGET Pulp::view` and must read `PULP_UI_PROVIDER` instead.
  `Pulp::view-native` is deliberately left undefined there: it promises no
  JavaScript engine, and every Vellum view target carries the provider's. A
  consumer naming it is refused at configure with that reason, so never map it
  to a Vellum target until Vellum exports a JS-free view.

## A platform header installed for per-binary recompilation is not capability surface

`PulpInstallRules.cmake` installs more than public API. The macOS ObjC cluster
under `core/view/platform/mac` is shipped as *source*, because ObjC class names
are process-global and every consumer binary has to recompile those translation
units with its own class-name suffix. A `.h` arriving in that install block is
a private header a consumer compiles against, not a header anyone includes.

So adding one fires this gate and there is nothing to classify: the path is
outside all six `PUBLIC_ROOTS`, no manifest key gains or loses a digest, and
`agent_capability_manifest.py --check` is green before and after. Run it anyway
and say so, rather than assuming it from the path.

The thing that *does* need care in that block is unrelated to capabilities and
easy to miss, so it is written down here because this is the skill an editor of
`PulpInstallRules.cmake` is sent to. A macOS ObjC translation unit is named in
three hand-maintained lists: `core/view/CMakeLists.txt`, this file, and
`_pulp_view_objc_srcs` in `PulpUtils.cmake`. Omitting the install entry makes
the `EXISTS` probe in `_pulp_apply_view_mac_objc_suffix()` fail, and that
`return()`s, dropping the per-binary suffix for *every* macOS ObjC class rather
than the new one. The binary still builds and still runs; it collides only when
a second Pulp plug-in is loaded beside it, in somebody else's host. The
`mac-objc-source-list-guard` ctest and its selftest exist to catch that.

The private headers those `.mm` files quote-include are in the same install
list, and the guard checks them too: a consumer compiles the cluster as one
generated per-binary translation unit that includes each `.mm` by absolute
path, so a header missing from the install breaks the consumer's compile
rather than its class names. `plugin_view_host_mac_view.h` (the shared
PulpPluginView / PulpGpuPluginView interfaces) and `mac_text_input_ranges.h`
are the ones a reader is least likely to expect there.

## A green `--check` says nothing about a module outside `PUBLIC_ROOTS`

`PUBLIC_ROOTS` in `tools/scripts/agent_capability_surface.py` lists exactly
seven domains: `audio`, `midi`, `music`, `playback`, `sequence`, `signal`,
`timebase`. Headers anywhere else are not scanned, not classified, and not
fingerprinted.

That matters most at the moment it is least visible. Adding a new optional
module under `core/` and exporting it — appending the target to
`PULP_SDK_TARGETS` and the directory to `_pulp_sdk_header_subsystems` in
`tools/cmake/PulpInstallRules.cmake` — ships its public headers in the SDK. Then
`agent_capability_manifest.py --check` prints `fresh; N keys and M public
headers checked` and exits 0, which reads like the new headers were reviewed.
They were not looked at.

Control the reading before trusting it:

```sh
python3 -c "import re; t=open('tools/scripts/agent_capability_surface.py').read(); \
print(re.findall(r'\"source\": \"([^\"]+)\"', t))"
```

If the new module's include root is absent, the manifest has no opinion about
it, and the header count staying put is the expected result rather than
evidence of coverage.

The `PulpInstallRules.cmake` edit is what fires the skill-sync gate for this
skill, and that is the right moment to make the call deliberately: does the new
domain belong in `PUBLIC_ROOTS`? A DSP or generator-facing surface does. An
authoring, packaging, or container surface — where "capability" would mean a
consumer contract with typed bindings and operational probes that do not exist —
does not, and adding it would mean manufacturing rows to describe headers no
generator claims. Record which way you went; silence here looks identical to
having never asked.

## A domain absent from the manifest is invisible, not absent

An unpublished domain does not read as "unknown" to the agents that consume this
manifest. It reads as "Pulp does not have this", because a capability search only
sees keys that exist. `agent-capabilities.json` carried 106 keys across `signal`,
`midi`, `timebase`, `audio`, `music` and `sequence` and **zero `timeline.*` rows**,
so two independent passes searching for a groove projector both found
`timebase.groove-kernel` — the strict non-reordering realtime subset — and never
saw `timeline::GrooveTemplate`, the canonical authored model the kernel's own
header points back to. One of them concluded a planned slice was impossible.

The tell is that nothing failed. Coverage was already `partial` with
`absence_semantics: unknown`, every gate was green, and the manifest was
internally consistent the whole time. A missing domain has no negative control of
its own, so when weighing whether a surface deserves a row, ask what a consumer
would *search* for and what it would conclude from finding nothing — not whether
anything currently complains.

When two rows are near-neighbours that differ in a load-bearing way, say so in
`state_model`, which the digest covers, rather than only in `summary`, which it
does not. `timeline.groove-template` names `timebase.groove-kernel` and states
that the authored table half may reorder events while the kernel refuses to, so
whichever one a search reaches first leads to the other.

## Publishing a row for a domain outside `PUBLIC_ROOTS`

Widening `PUBLIC_ROOTS` admits a whole domain to the header ledger and obliges a
reviewed disposition for every header in it. Publishing a capability does **not**
require that, and conflating the two turns a five-row change into a thirty-header
classification pass. `build_surface()` resolves a binding include that
`discover_headers()` did not inventory through `core/*/include/<include>`,
verifies its declared fingerprint, and requires only a `REVIEWED_MINIMAL_TARGETS`
owner. `pulp/host/*` has published this way for a long time.

Take that path when the generator-facing part of a domain is a minority of its
headers — a document/authoring subsystem whose musical-context types a generator
reads, with editing, persistence, schema and interchange headers around them that
no generator consumes. The domain then reports `not_inventoried` with a nonzero
capability count, which is the honest reading: these specific rows are reviewed
and the rest is unknown. Widening the root instead would demand a claim about
every neighbouring header that nobody measured.

Two edits are easy to miss on this path because the first one masks the second:

1. **`DOMAINS`** in `agent_capability_manifest.py`. Until the domain is listed,
   the row is rejected as an unknown domain.
2. **The `domain` enum in `docs/status/agent-capabilities.schema.json`.** This is
   a *different file* from the surface schema the four-edit list above names, and
   it fails only after `DOMAINS` already accepts the row —
   `$.capabilities[N].domain: 'x' is not one of [...]`, reported by the schema
   validator rather than by the registry, so it reads like a regenerated-artifact
   problem rather than a missing enum member.

## `--check` says `fresh` while the history is missing your key

`agent_capability_rederive.py` resets the generated artifacts to the protected
base before regenerating. Immediately afterwards `contract-history.json` can hold
a snapshot that predates the new key while `agent_capability_manifest.py --check`
reports `fresh` and exits 0 — because `--check` does not require the history to
contain the current contract. Measured: after a rederive a grep for
`timeline.groove-template` returned **0** while the control `timebase.groove-kernel`
returned 62; a following `--write` moved them to **1** and 63, and `--check` said
`fresh` in both states.

So do not read `--check` as proof the history recorded anything. Grep the history
for your own key alongside a key you know is already there, and compare both
counts. Then check `entries`: running `--write` after a rederive that already
wrote appends a **second** snapshot (61 → 63, ~35k lines for a change that needs
~18k). Restore the file from the protected base and run `--write` exactly once so
the diff carries one snapshot.

## Widening `PUBLIC_ROOTS` is four more edits, and each hides the next

The four coordinated edits above cover a new header inside a domain that is
already scanned. Admitting a whole new *domain* is a second, disjoint set, and
the tooling reveals them strictly one at a time — satisfying one produces an
error that looks unrelated to the one before it:

1. **`PUBLIC_ROOTS`** in `agent_capability_surface.py`. Until the root is
   declared, `discover_headers()` returns nothing for it, so the domain reads as
   fully reviewed because it is entirely invisible.
2. **The schema enum** in `docs/status/agent-capability-surface.schema.json` —
   in **three** separate places (the review-root `domain`, the inventory's
   `propertyNames`, and the frozen-entry `domain`). Miss one and a row that the
   surface script just legitimately produced is rejected as schema-invalid.
3. **`REVIEWED_MINIMAL_TARGETS`** in `agent_capability_registry.py`. The failure
   is `include has no covered public target owner`, which names the binding, not
   the missing map row. The value is the CMake **export** name
   (`Pulp::playback`), which `PulpInstallRules.cmake` derives from the target
   (`pulp-playback`) — not the target name itself.
4. **The compile probe's link list** in `test/cmake/quality_tests.cmake`. The
   generated link probe for `pulp-test-agent-capability-compile` cannot resolve a
   symbol from a subsystem the target does not link, so the probe fails at link
   time with no mention of capabilities at all.

Two preconditions are worth measuring before starting, because assuming either
one wastes the whole pass. The domain's headers must already install — the check
is the per-subsystem `install(DIRECTORY …)` loop over
`_pulp_sdk_header_subsystems` in `PulpInstallRules.cmake`, not the presence of
an `install(TARGETS …)` line. And the target must already be in
`PULP_SDK_TARGETS`; if it is not, adding it is itself public surface (see below)
and belongs in its own slice.

Partial coverage is the expected end state, and it must be spelled. Classify the
headers that are not part of the advertised closure as `infrastructure` with
empty `capability_keys`, never as `unsupported_capability`: an absent key means
*unknown*, and `unsupported_capability` asserts a fact about the header that
nobody measured.

## Splitting an exported target means exporting BOTH halves

`tools/cmake/PulpInstallRules.cmake` holds `PULP_SDK_TARGETS`, the list
`cmake --install` exports. If you split a target that appears in that list into
an umbrella plus its halves, **every half must be added to the list too**, not
just kept behind the umbrella name.

The trap is that the umbrella still installs fine on its own. What breaks is
the consumer: the exported umbrella's `INTERFACE_LINK_LIBRARIES` names the
halves, so a downstream `find_package(Pulp)` resolves a target whose interface
references targets the export set never defined, and fails there rather than at
install time. The symptom appears in someone else's build, one step removed
from the change that caused it.

`pulp-format` is the worked example: it exports as `pulp-format`,
`pulp-format-core` and `pulp-format-view`. Note also that the umbrella must
stay a real STATIC library rather than INTERFACE, because the export set
expects an archive artifact.

## Adding a target to `PULP_SDK_TARGETS` is public surface

`PULP_SDK_TARGETS` in `tools/cmake/PulpInstallRules.cmake` is the export set, so
appending a target publishes a new `Pulp::<name>` that outside projects can name
in `target_link_libraries` and `find_package(Pulp COMPONENTS ...)`. It carries
the ordinary compatibility weight even when the target is INTERFACE-only and
ships no archive.

Anything already in an exported target's link interface MUST be in that set:
CMake refuses to export a target whose interface names one that is not. So an
INTERFACE target introduced to narrow another target's link line is not optional
to export, it is required by the export that motivated it.

A target defined under `core/<x>/` but not owning a `core/` directory of its own
draws a `module '<x>': CMake links pulp-<name> but modules.yaml doesn't list it`
warning from `tools/check-docs.sh`. That warning is correct and unfixable from
`modules.yaml`, whose entries are validated against `core/<name>/` existing;
adding a row would convert a warning into a hard failure. `pulp-tracing`,
`pulp-perfetto` and `pulp-cpp` sit in the same position.

## A heavy selftest in `quality_tests.cmake` must declare `PROCESSORS`

The capability tests (`agent-capability-manifest-check`,
`agent-capability-manifest-selftest`, `agent-capability-rederive-selftest`)
share `test/cmake/quality_tests.cmake` with much heavier GPU and role-producer
selftests. CI runs that suite with `ctest -j8 --timeout 120`, and ctest's
scheduler charges a test one slot unless `PROCESSORS` says otherwise.

A test that spawns a subprocess tree while declaring the default single slot is
therefore co-scheduled with seven other tests that may do the same. Each then
inflates the others, and the ones nearest their budget time out — on a loaded
host, tests that pass comfortably in isolation fail together in a cohort, on
unrelated PRs, in varying subsets. The failure looks like flakiness or like a
break on `main`; it is neither.

When you register a test here:

- Declare `PROCESSORS 8` if it forks, builds, or drives subprocesses.
  `agent-capability-manifest-selftest` already does.
- Declare an explicit `TIMEOUT` when the work genuinely exceeds the suite
  default. `build.yml` sets `--timeout 120` specifically so one hung entry
  cannot burn the workflow timeout, and its comment directs long tests to set
  their own. An explicit `TIMEOUT` relaxes no assertion — every negative
  control still runs and still must refuse.
- Compare the measured baseline against 120 s, not against zero. On an
  unloaded Linux runner `agent-capability-rederive-selftest` takes 76.65 s and
  `gpu-first-visible-role-producers-selftest` 49.07 s. The first has roughly
  1.6x headroom and the second 2.4x, and both have timed out in the same
  cohort — so a slot declaration without a budget still leaves the tighter one
  failing under load.
- Measure before assuming which part is slow. Profiling a test's phases has
  repeatedly retired the obvious suspect: an analyzer's per-file `git show`
  hashing that costs seconds over the real tree ran against a two-file
  synthetic fixture and accounted for under 1% of runtime, while the true cost
  was the count of sealed-build invocations.

`RESOURCE_LOCK agent-capability-manifest-source` serializes the three capability
tests against each other, but it constrains nothing against tests holding a
different lock — it is a correctness guard for the manifest rewrite, not a
concurrency budget.

**Measure on the slowest runner the gate can land on, not the one you have.**
The required `macos` gate places on either Mac Studio, and M5 runs the same
suite roughly 1.5x slower than M3. A selftest measured at ~62 s on an idle M3 —
`gpu-recipe-catalog-selftest`, which builds throwaway clones per equivalence
class — is already over the 120 s default once that factor and a loaded host are
applied, even though the local number looks like comfortable headroom. Scale the
local measurement before deciding a test needs no explicit `TIMEOUT`.

## An installed `inspect/` control header is not a design-time capability row

`tools/cmake/PulpInstallRules.cmake` installs the capability-control executor
headers (`control_state_write_executor.hpp`,
`control_timeline_document_session_executor.hpp`, and their siblings) into the
same SDK that carries the design-time agent-capability contracts. Sharing an
install list is not sharing a registry, and the resemblance is the trap: the
headers declare typed request/outcome structs and a resolver, which reads like a
binding, so the reflex is to add a manifest row "for consistency".

Do not. Runtime operation metadata — operations, grants, instances, receipts —
is broker authority and stays outside the design-time manifest by construction.
A control operation is declared once in `inspect/src/control_manifest.cpp` and
its capability once in `capability_definitions.inc`; the CLI and MCP surfaces
then project it from `control_operation_registry()`. Nothing in that path reads
the agent-capabilities manifest, so a row added there would advertise a contract
no consumer resolves and no gate re-derives.

The practical consequence is a disposition, not a code change: a sequencer
exposure row covering a live control operation records
`design_time_agent_manifest: not_applicable` with that boundary as its
rationale, and never `gap` — `gap` claims someone owes the row, and nobody does.

What the install entry *does* buy is honesty on a different surface. Adding the
header to the install list is exactly what lets the same exposure row claim
`installed_sdk: exposed`, because an embedding host then links the typed source
seam rather than re-declaring it. Omit the install entry and that claim is
false, while the manifest row would still have been wrong.

## Humaniser kernel versus placed-device controls

`midi.humanize` 1.1 advertises the compatible future-attack spec update method
and supports a nonnegative timing floor. Its operational binding constructs a
kernel and invokes the update with a bounded spec. This design-time kernel
registration does not advertise placed-device parameter operations or grants;
the event-humaniser exposure ledger keeps those product-control gaps explicit.
## Sample-region capability rows

A sample-region capability describes a declared graph/control contract. Region
proof and runtime admission are the authority; capability rows and inspector
examples are projections. Keep unsupported latency, state-size, history, and
format projections explicit until their contracts and independent proofs exist.
Do not use vestigial flags or create a second DSP registry.

## Graph diagnostics are runtime inspection

A graph-owned custom-node diagnostics query can change a catalog-bound
`signal_graph_runtime.hpp` fingerprint without changing sample-region authoring
semantics. Refresh every existing binding to that header, but do not advertise
instance counters, availability, generation handles or provider reports as new
design-time capabilities. The sibling diagnostics descriptor is a runtime
inspection contract. Its new header follows the host directory install/Doxygen
parity rules; do not expand the deliberately closed sample-region header list
merely to force runtime diagnostics into the design-time catalog.

## A changed public header moves its fingerprint in two places

Adding a member to a fingerprinted public header (here `Processor::editor_prewarm()`
in `pulp/format/processor.hpp`) makes the pre-push agent-capability gate report
`public header fingerprint mismatch`, and `agent_capability_rederive.py` refuses
to derive counters until it is fixed. The hash lives in the header's fingerprint
fragment (`tools/agent-capabilities/fingerprints/<include>.json`, written by
`--accept-fingerprint <include>`) and, when a
pending sequencer-exposure row pins that catalog, in that row's evidence needles
too (`git grep` the old hash). Replace both with `shasum -a 256` of the header,
then re-run the rederive with `PULP_AGENT_CAPABILITY_BASE_REF=$(git rev-parse
origin/main)`; it reports whether the counters themselves need to move (often
they do not), and `agent_capability_manifest.py --check` plus
`sequencer_exposure_check.py --base origin/main` confirm both ledgers.

## A contract change reaches the history only on the following `--write`

`updated_history_entries` appends the manifest that was on disk BEFORE the
write (and only when it differs from the last entry), not the manifest being
written. So the first `--write` of a contract change re-records the base state,
appends nothing, and still reports writing `contract-history.json`; `--check`
says `fresh`. Moving the MIDI routers to major 2 showed it: from a base history
the first `--write` left 84 entries ending at major 1, and a second `--write`
produced 85 ending at major 2. Until the tool records the current manifest
itself, confirm that the last expanded entry
(`history_entries(document)[-1]["manifest"]["capabilities"]`) holds `<key>` at
the new `contract_version`, and that the file differs from the base by exactly one
entry before shipping.

## SignalGraph authoring contract header

`pulp/host/signal_graph_authoring.hpp` is a reviewed infrastructure header for
`GraphAuthoringReceipt` and `GraphAuthoringReceiptStatus`. Keep it in the
reviewed host tuple and minimal-target registry with an empty capability-key
list; it describes lineage validation vocabulary and does not advertise a DSP
capability. Refresh its byte fingerprint and the surface inventory when the
contract changes.

## SysEx core storage and representation

SysEx7 reassembly is reviewed MIDI infrastructure, not a new musical capability. Refresh both reviewed-header fingerprints and generated surface history after bounded-storage or copy-semantics changes.

## Audio callback clock changes

When a realtime clock implementation changes, refresh the owning public-header fingerprint before re-deriving capability counters. Keep first-use initialization out of the callback and validate the generated manifest and sequencer evidence against the protected base.

## FFT surface refreshes

When a DSP change modifies a fingerprinted signal header such as
`pulp/signal/fft.hpp`, update the registry fingerprint, re-derive the manifest
and surface counters against the protected base, and refresh the two sequencer
exposure evidence needles before running the gates. This keeps the generated
contract and its evidence rows aligned with the new header bytes.

## Routed spectral infrastructure headers

The runtime-only `pulp/host/spectral_graph.hpp` belongs in the explicit reviewed
host tuple and minimal-target table. Its typed ports and coherent telemetry are
infrastructure, not an advertised notation/catalog capability. A changed legacy
telemetry header graduates through a reviewed registry row; never rewrite the
frozen legacy baseline. After public header formatting, refresh fingerprints
before regenerating the manifest and consumption census.

## Bounded indexed control utilities

`pulp/signal/indexed_control.hpp` contains a caller-indexed control table reader
and scalar map/clip utility. Classify its public header as reviewed
`infrastructure` with `Pulp::signal` as the minimal installed target owner;
it does not advertise graph event transport or a standalone generator-facing
capability. The G-5 fixture covers external index pause/reverse, strict trigger
timing, and tested block partitions. Refresh the header fingerprint with
`agent_capability_rederive.py` when this utility changes.

## A new installed archive for the view-free Standalone host is not capability surface

`pulp-standalone-contract` is the view-free Standalone host library. Adding it
to `PULP_SDK_TARGETS` in `PulpInstallRules.cmake` installs no new public header
under a covered root, so there is nothing to classify. Because it is a STATIC
archive, its stem still goes into `release_product_matrix.json` in the same
change, or `test_installed_sdk_archives_match_release_matrix` fails.

## Typed trigger runtime exposure

`pulp/host/trigger_graph.hpp` is reviewed runtime infrastructure, not a new
generator-facing capability. Register its minimal installed owner as
`Pulp::host`; refresh the existing `signal_graph_runtime.hpp` and
`custom_node_events.hpp` binding fingerprints when their bytes change. A new
borrowed-buffer validity helper requires reviewing `pulp/audio/buffer.hpp` as
infrastructure owned by `Pulp::audio`, rather than rewriting its frozen legacy
baseline fingerprint. Re-derive against the protected base after integration.

The `CustomNodeEventBlock::triggers` field also touches sequencer-owned exposure:
maintain the pending bounded-trigger-runtime row with installed SDK evidence
and explicit product-control gaps. Neither that pointer nor the header ledger
admits arbitrary Custom trigger producers or claims complete G-5 support.

## Status-matrix truth edits are not capability surface

Correcting `docs/status/support-matrix.yaml` and `docs/reference/capabilities.md`
to match code that already exists (dropping a stale limitation, adding a row for
an existing renderer or example, changing a widget label) adds no public header
and changes no installed capability key. Run
`python3 tools/docs_generate.py generate` so the generated limitations block
follows the matrix, and do not touch the capability manifest for it.

The Docs column of `capabilities.md` links a guide or reference page, never an
example plugin page. The docs no longer carry per-example showcase pages, so a
capability that an in-tree example demonstrates links the guide that explains
the capability (for the GPU audio rows, `guides/gpu-audio-sdk.md`).

## Editing `processor.hpp` needs a fingerprint refresh in the catalog-performance script

`tools/scripts/agent_capability_catalog_performance.py` pins
`pulp/format/processor.hpp`'s SHA-256 in its `processor-hook` binding. Any byte
change to the header (a new non-virtual member counts) makes `--write`,
`--check` and `agent_capability_rederive.py` fail with `public header
fingerprint mismatch for pulp/format/processor.hpp` and no other hint. Set
`header_fingerprint` to `shasum -a 256 core/format/include/pulp/format/processor.hpp`
after the final edit (re-hash if you format or edit again), then run
`agent_capability_manifest.py --write`; for a side-table accessor like
`set_midi_learn_engine` no registry classification or counter change followed.

## G-5 host ingress header refresh

The host-event ingress adapter changes `pulp/host/graph_event_contract.hpp`
(reviewed as infrastructure) and `pulp/host/signal_graph_runtime.hpp`. Refresh
the registry fingerprint and the `agent_capability_catalog_signal.py` binding
fingerprints to the merged header bytes, then regenerate with
`agent_capability_manifest.py --write`. Leave `SURFACE_INVENTORY_VERSION`
alone: the surface change stays pending until version-at-land assigns it, and
the history keeps main's line-per-entry storage rather than a compact rewrite.
## Merging main into a branch that rewrote the contract history

A branch older than the digest-keyed history format (see the top of this
skill) may carry its own re-encoding of
`tools/agent-capabilities/contract-history.json`, for example a one-line
compact dump, and a `render_history()` helper to write it. On merge, take
main's history file and generator (`git checkout origin/main --
tools/agent-capabilities/contract-history.json
tools/scripts/agent_capability_manifest.py`), drop the branch's helper and its
tests, then re-apply only the branch's real counter or fingerprint changes and
run `--write` and `--check`. Never keep the branch's history blob: it shows up
as millions of deleted lines and replaces main's format. Worked example
(2026-11-08, the G5 host-ingress adapter): after the merge, the diff against
main shrank from -2,530,508 lines to the PR's own 15 files.

## A new overload in `audio_file.hpp` costs a fingerprint refresh, not a bump

`audio_file.hpp` is a reviewed infrastructure header. Adding a declaration to it
(for example the atomic WAV writer's `WavReplace` overload) changes its bytes, so
`--check` fails until the fingerprint in `agent_capability_registry.py` is updated.
Edit only that hash, then run `agent_capability_rederive.py` against the base: it
confirms the counters stay at the base value (no manual `SURFACE_INVENTORY_VERSION`
bump) and rewrites `agent-capability-surface.json`. Hand-bumping the version, as
the section above describes for other headers, was not needed here.

### Graph notation transport

`pulp/host/graph_patch.hpp` is reviewed host infrastructure for catalog-derived
notation and diagnostics, not a new DSP capability inventory. Keep it in
`REVIEWED_HOST_HEADERS` and refresh its registry fingerprint after header edits.
The bounded notation profile does not qualify every node or complete live reload.

## Isolated host headers require the same refresh

Changes to the isolated CLAP host headers, including
`isolated_plugin_slot.hpp`, `signal_graph_execution_snapshot.hpp`, and
`signal_graph_runtime.hpp`, update their surface fragments and fingerprints.
Run rederive, fingerprint acceptance, manifest write, and installed-consumer
checks together; do not hand-edit generated fragments or treat a passing worker
test as sufficient provenance evidence.

## A new host-side header with no generator-facing capability

Application plumbing (for example a device session class under `pulp/audio/`)
still trips `unclassified public header`. Add an `infrastructure` entry to
`REVIEWED_HEADERS` in `agent_capability_registry.py` with a placeholder
fingerprint, run `agent_capability_manifest.py --check`, copy the digest it
prints as `got sha256:...` into the entry, then run `--write`. Stage the new
`docs/status/agent-capability-surface/headers/...json` fragment, which `--write`
creates untracked.

A new `pulp/host/` header needs one more step: name it in
`REVIEWED_HOST_HEADERS` (`agent_capability_surface.py`) and in the target table
in `agent_capability_registry.py`, or it is never reviewed. Do not hand-bump
`SURFACE_INVENTORY_VERSION`; run `agent_capability_rederive.py`, which leaves it
at the base value for the post-merge assignment, and `--check` then reads fresh.
`pulp/host/custom_node_oversampling.hpp` was added this way.

## Registry-literal headers: a comment edit still needs the literal updated

A header that `agent_capability_registry.py` lists with its own `fingerprint`
literal (an infrastructure header such as `pulp/midi/device.hpp`) fails `--check`
after any byte change, including a doc comment. `--accept-fingerprint` refuses it
("no capability binding names ..."). Replace the literal in the registry with the
digest `--check` reports, then run `--write` and `--check`; the only generated
change is that header's surface fragment.

A small non-capability addition (a lifecycle helper such as `midi::warm_up()`)
belongs in the existing reviewed header it extends, not in a new public header:
a new `core/midi/include/pulp/midi/*.hpp` fails `--check` as an unclassified
public header until it is registered. Keep test-only seams in a `core/*/src/`
header that the test includes by relative path.

## An optional integration package's headers install through PulpInstallRules

Headers under an optional `integrations/<package>/include/pulp/` root are
installed by a conditional block in `tools/cmake/PulpInstallRules.cmake` and
listed in the Doxyfile INPUT roots plus `doxygen_installed_header_check.py`.
Adding a package means adding all three, or the installed-header parity check
fails.

## Offline SysEx dump inspection

`midi.sysex-dump-inspection` binds `SysexDumpView::parse` in
`pulp/midi/sysex_dump.hpp`. The view validates the whole borrowed byte range
and exposes source offsets for complete raw frames. File I/O, MIDI endpoint
selection and runtime grants remain outside this capability.

## Exact MIDI parameter-write capability

`midi.midi1-parameter-write` binds `MidiParameterWrite::encode` in
`pulp/midi/parameter_write.hpp`. The binding is the checked integer encoder.
MPE helpers specialize it for zone setup and pitch range. Endpoint selection,
delivery scheduling and hardware acceptance belong to the caller.
`encode` is the only way to make a sequence: the public constructor takes a tag
type that only the class can name. Keep it that way instead of a private
constructor, which MSVC 14.52 refuses (C2248) in a `constexpr` call to `encode`.

## Held-pitch MIDI 1 transposition

`midi.held-pitch-transpose` binds `HeldPitchTranspose<>` through
`pulp/midi/held_pitch_transpose.hpp` and `Pulp::midi`. Use it when a MIDI
effect needs to release the pitch that actually sounded after the shift has
changed. Reserve and limit the destination buffer before processing, and
keep processing subsequent blocks to deliver any deferred releases. The
caller owns sidecars and selects the range and poly-pressure policies.

## Commit IDs are 40 or 64 hex

`agent_capability_history.py`, `sdk_capability_handoff.py` and the GPU first-visible A3 scripts accept a full lowercase commit ID of 40 hex (SHA-1) or 64 hex (SHA-256), never 41 to 63.

## Resampling header review

`pulp/signal/fractional_delay.hpp` is the binding header for
`signal.fractional-delay`. Review ownership changes as well as declarations:
moves preserve the destination stream and leave the source unprepared, while
copy support remains available. Accept its fingerprint with
`agent_capability_manifest.py --accept-fingerprint pulp/signal/fractional_delay.hpp`.
The half-band and oversampling headers are infrastructure entries with registry
fingerprints. Their finite-sample and stable-design guards do not add a capability.
Refresh those literals, then run `--write` and `--check`.

## Input guards in reviewed signal headers

Recursive signal guards need stream-level proof as well as a fingerprint refresh.
Compare finite output against the prior header bytes, then compare recovery with
a reference stream that preserves history. Exercise scalar and block paths,
including stereo lane independence and oversampling before updating the registry.

Before accepting a fingerprint for a new input guard, check what it does to valid values.
A setter that ends in `std::clamp` needs a NaN case only: `std::isfinite` would also turn an
infinite rate into the neutral value instead of the ceiling. Values that divide or wrap
(sample rate, phase) do need the finite check.

## Fast-math header fingerprint refresh

Changes to `pulp/signal/fast_math.hpp`, including denormal handling or other inline implementation fixes, change its reviewed infrastructure fingerprint. Update the matching `REVIEWED_HEADERS` digest in `tools/scripts/agent_capability_registry.py` and regenerate `docs/status/agent-capability-surface/headers/pulp/signal/fast_math.hpp.json`. Keep capability keys empty because this header is reviewed infrastructure.
## Transient reset timing

`pulp/signal/transient_phase_policy.hpp` is reviewed infrastructure. Its
refractory interval counts every analyzed frame, including silence. Keep the
float and double onset/reset regression when changing that interval; it does
not add a generator capability.
## Phase coordinator infrastructure updates

Changes to `pulp/signal/multichannel_phase_coordinator.hpp`, including inline
state-recovery fixes, require updating its reviewed infrastructure fingerprint
and rationale in `tools/scripts/agent_capability_registry.py`, then regenerating
its surface fragment under `docs/status/agent-capability-surface/headers/`.
Keep the entry's capability keys empty because the coordinator is realtime
infrastructure rather than an independent generator capability.

## Analysis frontend binding fingerprint

An implementation edit in `pulp/signal/analysis_frontends.hpp`, including a
SuperFlux history fix, changes the binding fingerprint even when public
signatures stay the same. Run
`agent_capability_manifest.py --accept-fingerprint pulp/signal/analysis_frontends.hpp`,
then `--write` and `--check`. Commit the accepted fingerprint and the regenerated
header surface fragment together.

## Realtime reverb-family header review

The scalar `pulp/signal/{chorus,phaser,reverb}.hpp` headers are reviewed
infrastructure. When their inline processing changes, refresh each reviewed
header fingerprint and regenerate its surface fragment with
`agent_capability_manifest.py --write`, then verify with `--check`. Validate
that non-finite stream samples cannot enter recursive delay or all-pass state,
and keep the capability keys empty because these processors are not standalone
agent bindings.

## Plug-in sandbox permissions are separate

Network, microphone and file access of built plug-ins is not an agent
capability. It lives in `tools/permissions/permissions.json`, installed beside
the CMake modules.

## Lo-fi wavetable preparation

`pulp/signal/osc/wt_lofi.hpp` is reviewed playback infrastructure with
caller-supplied tables. Preparation initializes the default reconstruction
filter without clearing an already prepared stream. Keep default-path spectral
coverage and explicit raw-mode checks when refreshing its registry fingerprint.
