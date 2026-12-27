# Pulp SDK public surface

Pulp ships reusable contracts, runtime primitives and format adapters.
Each application, plug-in or example builds its own headers against the SDK.
Keep instrument profiles, presets, artwork, branding and product-only tests
in the consuming repository. Vellum owns generic DesignIR, native interaction,
pointer capture, keyboard focus, accessibility and imported controls.

## Before adding a public contract

1. Search existing SDK headers, tests and help. Run `pulp authority list`.
   Show why a shared primitive needs to change and name two independent uses.
2. Register new public headers in the consumption census. For a shared control,
   describe its parameter, gesture and event routing using `HostParamSurface`,
   Vellum `GestureTracker` and the instrument-event queue where applicable.
   Update indexed help and test the consumers against an installed SDK.
3. Check the committed range locally from the repository root.

   ```bash
   python3 tools/scripts/sdk_public_surface_check.py --base origin/main --candidate HEAD
   ```

## What the required check covers

On pull requests to `main`, the required `Vellum trusted freeze` check uses
the protected branch's SDK checker on the proposed merge. It also checks
the complete merge group from protected main, including earlier queued
entries. The proposed files are data. Editing a checker or resolver in
the change cannot replace the one that judges it. The first group that
installs the checker must leave headers, the census and registration alone.

The pull-request path runs the protected base workflow. GitHub selects the
workflow definition from the proposed merge group for a `merge_group` event.
The merge-group result is therefore an ordinary required status consumed by
branch protection. This PR cannot make that workflow definition or its status
publisher protected. A protected publisher or an independent status service is
tracked in issue 14332. Changes to these workflow definitions still require
standing review and an exact-head verdict.

The version and skill sync workflow also exercises the proposed checker
on pull requests to `main` and `develop` and on each merge group entry.
It compares the event commit with the merge base. The check recognizes
`.h`, `.hpp` and `.inc` files under `include/pulp` and
`include/pulp_tooling` throughout the repository. It rejects nonregular
files, symlinks at or under public include roots and changes that
duplicate another public header byte for byte.

New public headers must stay out of test and example directories. This
includes singular and plural directory names in any letter case. Existing
public test APIs remain supported.

The baseline includes conventional and registered public paths at the
merge base. Newly public files are checked even when their contents
are unchanged. Before registration the checker applies the structural
checks above. Registration enables the product vocabulary and the
comparison with `docs/status/consumption-profiles.json` from the candidate
commit. Names are relative to each include root. They must be unique on
case-insensitive volumes and no file may also be a parent directory.

A separately reviewed policy can also register roots for comparison with
the consumption census and identify product terms to protect. The first
change that adds a policy must pass its checks. Later changes cannot
remove the policy, narrow its roots, weaken the vocabulary or add census
exceptions.

Reviewers still check for semantic overlap, unlisted product details, useful
control mappings and evidence from each consumer. Installed files, generated
content and resources require a separate package inspection.
