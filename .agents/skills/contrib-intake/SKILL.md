---
name: contrib-intake
description: Hold outside contributions outside fleet Macs and organization branches until Daniel directly approves the exact source and revision; use only a proven hosted intake route for provisional tests.
---

# Taking in an outside contribution

An outside contribution may arrive as a fork PR, issue, patch series, or bundle.
An organization branch can carry the same outside commits. Its branch owner does
not change their provenance. [PR 14489](https://github.com/Generous-Corp/pulp/pull/14489)
carried commits from fork [PR 14463](https://github.com/Generous-Corp/pulp/pull/14463),
[PR 14465](https://github.com/Generous-Corp/pulp/pull/14465), and
[PR 14468](https://github.com/Generous-Corp/pulp/pull/14468) onto an organization
branch; the fork-only CI guard then no longer applied. Treat this as the failure
to prevent.

## Before the owner's yes: read the diff only

- Keep the original PR or delivery ref as the review surface. On any fleet Mac,
  including a Tart guest, do not fetch the candidate into a worktree, check it
  out, build or test it, cherry-pick it, apply patches, or adopt it onto a
  Generous-Corp branch. Do not run scripts, hooks, workflow steps, package
  managers, or test fixtures from it.
- Read the diff and commit metadata through the GitHub UI or read-only API.
  Inspect build, workflow, hook, dependency, and script changes carefully. A
  benign-looking source file does not authorize execution.
- Record the original PR or delivery URL, exact revision, author and committer,
  touched paths, a plain summary, and gaps in review. Unknown provenance is
  outside until resolved. A squash or rewritten author can erase commit
  metadata, so follow adopted-from links and the delivery record too.
- Mark the intake `owner-decision` and give three plain lines: where the code
  came from and its SHA; what it changes; and that owner approval is needed
  before normal Mac CI or adoption. The label is a merge hold, not a runner
  isolation mechanism.
- Never click **Approve and run** on a fork PR. Existing PR workflows can route
  to self-hosted Macs. Do not dispatch an improvised hosted run either. A
  provisional run is allowed only through the reviewed protected-main intake
  workflow after its trusted classifier and independent Mac admission refusal
  are deployed and proven. The same restriction covers dispatches and any
  downstream jobs. Hosted results never lift the fleet Mac hold or authorize
  adoption or merge.

This hold also applies to a PR from our own repository when it carries outside
authorship or links to outside code. A fork-only workflow condition cannot
protect an adopted branch. Until the classifier and independent Mac admission
guard are proven, do not claim this boundary is automatic.

## What counts as the owner's yes

Ask for a direct answer naming the original source and exact revision, and
record exactly which action it permits in the crew's authoritative state.
Do not infer approval from an automatic rule, a proxy answer, an issue comment,
label, PR approval, or workflow dispatch made with the owner's GitHub login:
agents can use that login too. This process rule is not a technical proof that
the owner, rather than an agent, used a shared account. If the source revision
changes, the action differs, or the scope is unclear, keep the hold and ask again.

Routine automated dependency updates need a separate hosted-first policy, not
an individual request to the owner for every bump. Until that policy and the
Mac admission guard are proven, do not send such updates to Mac runners. A new
package source or privileged release input keeps its existing owner gate.

## After the scoped yes

Only then may an agent import the exact approved source into its own worktree
under the host worktree root, preserving original authorship and the source PR
link. Resolve the delivery ref to its immutable commit ID before importing,
compare it to the approved ID, and refuse a moved ref. Verify the imported
commit set against that same ID before any build.
Read the complete diff again, including scripts and build surfaces. Run the
repository's normal governed gates and negative controls, obtain a separate
review, and open one unarmed PR. Merge `origin/main` as required; never rebase
or force-push an approved head. A new source revision returns to the hold.

Do not use an outside contribution's own tests as the only proof. Its gaps
list and any unresolved behavior become the adopting agent's work. Normal
required CI, review, and merge admission apply only after the scoped yes.
