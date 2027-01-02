# AGENTS.md

Read [`docs/dev/code-rules.md`](docs/dev/code-rules.md) first: the one-page card of design, style, real-time safety and test rules.
Then read `CLAUDE.md` before making any changes.

Before changing files, run `tools/scripts/worktree_lineage.sh show --path .`.
If the worktree is superseded, merged, or archived, follow its recorded
successor/disposition instead of resuming it. If no status is recorded,
classify the worktree before editing.

A review subagent runs read-only and returns a patch; an agent edits only worktrees
it created. Set `PULP_AGENT_OWNER` to your lane label so the pre-push ownership
guard can refuse edits made in another agent's active worktree.

## Code from outside contributors

Before Daniel explicitly approves the exact outside source and revision, read its
diff only. On any fleet Mac, do not fetch it into a worktree, check it out, build it,
test it, cherry-pick it, apply its patches, or adopt it onto a Generous-Corp
branch. This includes a Tart guest on a Mac and a branch created by one of our
agents. A same-repository PR does not make outside-authored code trusted. Keep
the original fork PR or other delivery ref as the review surface and mark the
work `owner-decision`; see `.agents/skills/contrib-intake/SKILL.md`.

An action made with Daniel's GitHub login is not proof of his yes: agents can
also use that login. Record his direct answer and its exact source and action
scope before moving to the normal path. A changed source revision needs a new
answer. Unapproved outside code stays off fleet Macs even after the hosted
workflow and Mac guard launch. After Daniel approves that exact source, revision
and action, it may follow the normal governed path.

## Public SDK ownership

Follow the [SDK ownership checklist](docs/reference/sdk-public-surface.md)
before adding a public header. Reuse existing contracts, keep product code
in consumers, and document unified control routing and consumer tests.

## Choosing a UI stack

The default UI is Vellum on Skia/Dawn. RmlUi (an opt-in Vellum component) and a
bring-your-own native surface are alternatives for stated reasons only, never
an agent's own pick. Read `CLAUDE.md` "Choosing a UI stack" and the `rmlui`
skill before writing or choosing an editor's UI technology.

## Decisions contract (read before touching fleet/CI config)

Settled build-system, CI, and release-automation decisions are recorded in
[`.agents/contract.toml`](.agents/contract.toml) — a schema-versioned, layered
(generic `default` layer + `pulp` overlay), agent-neutral file. Each decision
was bought with an incident; several were re-proposed by past agents and cost a
planning cycle each. Before proposing or writing a change to CI/fleet config
(the merge queue, Namespace/paid runners, auto-rebase or `--adopt-head`,
bump-at-merge, ccache depend-mode, squash auto-merge, static runner names, the
Debug macOS lane, warm build dirs), read the relevant rows:

```bash
python3 tools/scripts/decisions_contract.py --mode list                          # all rows
python3 tools/scripts/decisions_contract.py --mode surface --base origin/main    # rows your diff touches
python3 tools/scripts/decisions_contract.py --mode validate                      # schema-check the file
```

Reversing a decision requires first proving its motivating incident class can no
longer occur (Step Zero). The read surface and the SessionStart/PostToolUse
hooks (`hooks/scripts/decisions-contract-*.sh`, wired for both Codex via
`.codex/hooks.json` and Claude via the plugin) are advisory context only — the
authoritative block is this CLI's `validate` gate plus CI required checks.

## Pulp landing loop (queue throughput)

An open PR and a landable PR are different states. The path is:

1. **Author:** open with `shipyard pr --base main --no-arm`, then stop. The author never approves, arms, enqueues, auto-merges or merges its own PR.
2. **Review:** a standing reviewer on m3 reviews the exact full head SHA and ends with `verdict: APPROVE head:<sha>` or `verdict: HOLD head:<sha>`. A review of an older head is not approval of the current head. `shipyard review-verdict --repo Generous-Corp/pulp --pr <n> --json` is the read-only authority.
3. **Admission:** the m3 steward tick (every 5 minutes) enqueues approved, non-draft PRs with green required checks into GitHub's native merge queue, which batches up to 5. Check `shipyard landing --repo Generous-Corp/pulp --json` and the GraphQL `mergeQueueEntry` before diagnosing capacity. Log: `~/Library/Logs/shipyard-steward-tick/summary.log` on m3.
4. **On a HOLD:** fix what it names, with a test. Merge `origin/main` (never rebase or force-push, and do not chase `BEHIND`). Push once and comment `repaired: ... at <sha>`.
5. **macOS first:** a Windows- or Linux-only failure gets a `PARKED/<platform>` issue with evidence and does not block a macOS landing.
6. **Skipped by the pipeline:** PRs labelled `superseded`, `owner-decision` or `PARKED/<platform>`.
7. Launch agents with `sr claude` / `sr codex`; use the smallest model that fits.

A queue entry that disappears is an ejection until `main` and the PR state prove a merge; inspect the failing merge-group checks before asking for re-admission.

### Stalls and reviewer failover

- A review has a roughly 30-minute deadline. Check the m3 reviewer/team-lead
  session is alive, nudge it once with the exact PR number and head, then route to
  the other counted m3 reviewer. Do not approve as the author, copy a reviewer
  marker, or wait indefinitely for a dead session.
- If m3 is unavailable, keep the PR unarmed and report the exact missing reviewer
  evidence. A Codex/Claude fresh-eyes review can find defects, but it does not
  become a counted approval unless it runs through the configured m3 reviewer
  identity and session stamp.
- Queue capacity and build placement are separate. Never make m1 a universal gate
  by habit or edit runner labels to unblock one PR. Use the live `shipyard landing`
  placement and the workflow resolver; route a stalled runner through the
  fleet/TartCI recovery procedure and preserve the required-check contract.
- Do not fill the queue with chore bumps while material PRs wait for review. The
  sweep should prioritize approved, green material work, then admit independent
  ready PRs until the live queue batch window is full.

## Vellum source-authority routing

`.github/vellum-ownership.json` is the authoritative source-routing projection.
For slices whose state is `framework-authoritative-transferred`, new generic
framework/rendering/UI work originates in `Generous-Corp/vellum`; Pulp changes
are limited to explicitly Pulp-owned integration, adaptation, or compatibility
work and must carry the required immutable change-event declaration.

**The temporary inheritance exception (owner decision 2026-10-04) has ended
for the transferred slices.** Vellum's export `20261102-0f616a440cec` carries
everything it let land in Pulp, and Pulp's copy of every transferred-slice path
is frozen (`frozen_paths` in `.github/vellum-export-receipt/pin.json`): a change
to one fails the "Vellum freeze" check unless its change event has disposition
`framework-backport` or `emergency-exception`. The inheritance ledger is
retired; its entries stay as history. A change to any other path Vellum's
receipt exports still needs an event stating `vellum_inherits` (see
`docs/contracts/vellum-extraction-freeze.md`, "Receipt mode").

Do not widen, narrow, or reverse an active slice in a routine Pulp change. Any
such boundary change requires the separately reviewed cross-repository
protocol and evidence plan in
[`danielraffel/pulp-planning@d7cd07b8f9a3fff0061bf3c1e84c3e9f719b3ea7`](https://github.com/danielraffel/pulp-planning/blob/d7cd07b8f9a3fff0061bf3c1e84c3e9f719b3ea7/2026-08-08-vellum-catch-up-convergence-and-adoption-plan.md).
If that artifact is unavailable, stop and request the plan rather than
inferring a boundary change.
