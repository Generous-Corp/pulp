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

The version and skill sync workflow checks pull requests and merge groups.
It compares the event commit with the merge base. The check recognizes
`.h`, `.hpp` and `.inc` files under `include/pulp` and
`include/pulp_tooling` throughout the repository. It rejects nonregular
files and changes that duplicate another public header byte for byte.

New public headers must stay out of test and example directories. This
includes singular and plural directory names in any letter case. Existing
public test APIs remain supported.

The baseline includes conventional and registered public paths at the
merge base. Newly public files are checked even when their contents
are unchanged. The checker reads `docs/status/consumption-profiles.json`
from the candidate commit and resolves names relative to each include root.

A separately reviewed policy can also register roots for comparison with
the consumption census and identify product terms to protect. The first
change that adds a policy must pass its checks. Later changes cannot
remove the policy, narrow its roots, weaken the vocabulary or add census
exceptions.

Reviewers still check for semantic overlap, unlisted product details, useful
control mappings and evidence from each consumer. Installed files, generated
content and resources require a separate package inspection.
