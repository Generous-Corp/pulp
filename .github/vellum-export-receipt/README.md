# Pinned Vellum export receipt

`vellum_freeze_check.py --receipt-mode` (implemented in
`tools/scripts/vellum_receipt_drift.py`) reads this directory to decide which
Pulp paths Vellum's newest mirror export copied.

- `<export_id>.json` is a byte-for-byte copy of Vellum's
  `provenance/mirror/receipts/<export_id>.json`. Its git blob id equals the one
  in the Vellum repository, so `git hash-object` on this file and
  `ghapp api repos/Generous-Corp/vellum/contents/provenance/mirror/receipts/<export_id>.json --jq .sha`
  must print the same value.
- `pin.json` names that copy, its SHA-256, and `frozen_paths`: exact paths, or
  directories ending in `/`, whose Pulp copy is frozen. A frozen path owes no
  inheritance decision, because it is not edited in Pulp: a change to one
  fails unless a change event it adds covers the path's transferred slice with
  disposition `framework-backport` or `emergency-exception`. `frozen_paths`
  lists the paths of the transferred slices in
  `.github/vellum-ownership.json`, minus the paths the owner has unfrozen;
  `test_vellum_receipt_drift.py` holds the two equal through its
  `owner-unfreezes.json` record, which names each exact path, the URL of the
  freeze owner's approval comment, and that comment's author; an unrecorded
  pin deletion fails. The author is recorded evidence, not checked against
  GitHub. A transferred slice cannot change, so an
  unfrozen path keeps its slice and leaves only the pin. Its edits still need
  a change event for that slice, with an explicit `vellum_inherits`.

The check reads both files at the base commit of a change, so editing them
takes effect for the changes after the one that edits them. That makes an edit
here an ownership decision for every later change: review it as one. The check
proves the copy is self-consistent and that its `pulp_sha` is real Pulp
history. Where a Vellum reader token is present (the trusted lanes), it also
requires the copy's Git blob id, at the base and at the head, to equal the one
Vellum's `main` serves for `receipt_source`; the untrusted job has no token and
skips that comparison. Re-pin by copying
the new receipt, updating `export_id`, `receipt_path`, `receipt_source` and
`receipt_sha256` together, and removing the old copy. The pin cannot be deleted
while the guard runs.

`framework-transfer.json` records Vellum's transfer of an export's units into
its native `framework/` root: the Vellum pull request, the commit that merged
it (`framework_commit`), the SHA-256 of `provenance/framework/transfer.json`
at that commit, the export and its Pulp commit, and the exact Pulp paths
transferred. It is not here until Vellum's transfer has merged; it lands in its
own change, after the rule that reads it. No re-export follows it, so while the
record is at a change's base, receipt mode refuses `vellum_inherits: true` on
every path it judges (exported, producer or source-directory, whichever export
named it) and on any event covering a frozen path; `false` records a Pulp-only
edit. In the trusted lanes, `framework_commit` must be on Vellum's main, it must be
the record's pull request's merge into main (that pull request's
`merge_commit_sha`), and the record must equal Vellum's transfer record at that commit; a later Vellum edit
to its record does not affect this one. It cannot be removed or edited once it
lands.

A changed exported path needs an added event that states `vellum_inherits`:
a change event or expansion-watch event that covers it, or an export event under
`.github/vellum-export-events/`:

```json
{
  "schema_version": 1,
  "event_id": "20261101-example-exported-change",
  "kind": "exported-path-change",
  "created_at": "2026-11-01T12:00:00Z",
  "receipt_export_id": "20261102-0f616a440cec",
  "paths": ["core/state/src/store.cpp"],
  "vellum_inherits": false,
  "rationale": "What changed, and why Vellum does or does not take it.",
  "vellum_ref": "Generous-Corp/vellum#905"
}
```

While the framework transfer is in effect, an added export event's `false` must
say where Vellum stands, because Pulp's copy of these paths goes away at the
cutover flip and a fix that lives only there is lost. The claim is the
`vellum_needs_basis` field:

- `"vellum_ref"` with a `vellum_ref`: `Generous-Corp/vellum#<issue>` for the
  issue tracking the port, or `Generous-Corp/vellum@<40-hex>` for the Vellum
  commit that already has the change. The trusted lanes check that the issue is
  a Vellum issue (not a pull request) and the commit is on Vellum's main.
- `"not_applicable"` with a `vellum_needs_reason` of at least 24 characters,
  and no `vellum_ref` key at all (an explicit `null` counts as present).

The reason is for the reviewer; the check never parses it. A reason that reads
"Vellum already has this" under `not_applicable` is a review finding, not a
check failure: if Vellum has or will make the change, use the `vellum_ref`
basis. Before the transfer, a plain `false` needs no claim.

The event decides the commit that adds it and any commits listed in
`covers_commits` (full SHAs, sorted), not every later edit of its paths. Each
non-merge commit in the change that touches a path the event decides must be
one of those. The deciding events are the ones left after supersession, so a
superseded event's commit does not cover its correction. Commits are read in
full, without history simplification, so a merge that keeps one side's version
of a path does not hide the other side's edit. A fix committed before its
event, or a second fix to the same file, is listed after its claim is
re-checked. Merge commits are not counted, so merging main needs nothing. A listed SHA outside the change's range covers
nothing there and is ignored. A change or expansion-watch event's `false` no
longer decides a path after the transfer; use an export event.

A re-pin applies to the changes after it, so an open branch whose added event
names the previous `receipt_export_id` fails until its event is rewritten;
merging main does not do that. `python3 tools/scripts/vellum_receipt_drift.py
--repin-events` rewrites the export events the branch adds (never one already on
`origin/main`) to the id pinned on `origin/main`, and drops paths an export event
on `origin/main` already decides when the branch does not change them again.
Commit the result: receipt mode reads committed HEAD.

Two added events that state different values for one path fail as a conflict.
To correct a landed export event, add a new one naming it in `supersedes`
(sorted event ids). The correction may list only paths the superseded event
also lists, and for those paths only the correction's value counts. It may list
a path its own change leaves untouched.
