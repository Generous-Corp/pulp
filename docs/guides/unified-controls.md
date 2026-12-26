# Unified controls and SDK ownership

Pulp is the shared SDK. It contains product-agnostic DSP primitives, host
contracts, event queues, and control semantics that more than one consumer can
reuse. A product owns its instrument names, artwork, presets, imported design,
and product-specific presentation. It should consume the Pulp SDK instead of
copying a Pulp implementation into its own tree.

## Where a change belongs

- Put a reusable signal, gesture, note-event, parameter, or host contract in
  Pulp.
- Keep product profiles, instrument artwork, imported UI, and product-only QA in
  the consuming project.
- Keep generic DesignIR, native pointer and keyboard interaction, accessibility,
  and imported-control lifecycle work in Vellum according to the ownership map.

Before adding a primitive, search the existing public headers and the
`pulp authority` output. Extend the existing contract when it already expresses
the behavior. Do not add a second helper with a new name for the same gesture,
parameter, note-event, or host-surface semantics.

## Required evidence for a new shared control

1. Add the public header to the generated installed-SDK inventory.
2. Add one canonical row to `docs/status/sdk-unified-controls.json` when the
   header carries a reusable control or physical-model contract. The row names
   its unified-control seams, consumers, and this guide.
3. Add a focused test. Consumer compile or runtime evidence belongs to the
   consumer lane and must identify the SDK artifact it exercised.
4. Expose the contract through existing `HostParamSurface`,
   `Vellum GestureTracker`, and instrument-event queue seams where applicable.
5. State the exact SDK source head and artifact identity in any consumer receipt.

The source selftest checks the candidate commit against the immutable lane base
for changed public headers. It validates policy, inventory, manifest references,
and explicit seam declarations; it does not create consumer receipts or prove
runtime behavior. A source-only product header, a copied implementation, a
missing inventory row, or an undocumented control contract fails closed.

## Release boundary

The Pulp SDK must not ship Physical Studio, Forge, SWAM, PMS, or another
consumer's assets, profiles, or private implementation. Compatibility headers
that retain a historical product term are explicitly listed in the policy and
must not become a place to add new product behavior. New product-specific
terms in a shared header require a reviewed policy change and a consumer
boundary explanation.

The staged SDK also carries framework-owned Vellum bridge headers and generated
build metadata. Those paths are explicitly listed in the policy's staged-header
allowlist. The allowlist does not suppress product-vocabulary scanning or add
those headers to Pulp's reusable-control inventory.

Use `python3 tools/scripts/sdk_public_surface_check.py` before opening a PR.
Use `--sdk-prefix <prefix>` on a staged SDK to verify that every inventoried
public header is installed and that no example or product tree leaked into the
prefix. The CMake install flow runs that staged-prefix check automatically, so
the same boundary is enforced for local SDK installs and release packaging.
When the SDK is configured with `PULP_UI_FROM_VELLUM_IN_TREE=ON`, the install
flow derives the intentionally omitted UI and legacy-host headers from the
authoritative CMake install lists and verifies the generated inspector bridge
byte-for-byte. Vellum integration headers are admitted as an exact, hashed set
from the enabled adapter targets. It still rejects unrelated staged headers or
modified adapter contents.
For a manual Vellum-mode receipt, pass the generated context explicitly with
`python3 tools/scripts/sdk_public_surface_check.py --sdk-prefix <prefix>
--staged-context <build>/PulpSdkPublicSurfaceContext.json`. The checker proves
path membership and bytes. Semantic duplication review, control behavior, and
consumer evidence remain required in the PR review and focused test lanes.
