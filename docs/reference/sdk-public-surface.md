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
It uses the event commit and the resolved comparison base. The source check
compares the public `.h`, `.hpp` and `.inc` roots in
`docs/policies/sdk-public-surface.json` with the consumption census. It
rejects missing entries, nonregular files and conflicting destinations.
Adapter headers under `integrations/*/include/pulp` participate in the
duplicate and product checks automatically. Adapters listed in the core
census must also match its inventory.

A changed header fails if it duplicates another header byte for byte, adds
a listed term in a new path or increases the number of occurrences in its
contents since the merge base. The check separates words in mixed-case
identifiers and reads entire files. Existing terms may be removed. A change
cannot remove protected terms, narrow roots or add census exceptions.

Reviewers still check for semantic overlap, unlisted product details, useful
control mappings and evidence from each consumer. Installed files, generated
content and resources require a separate package inspection.
