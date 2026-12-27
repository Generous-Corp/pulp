# Pulp SDK public surface

Pulp ships reusable contracts, runtime primitives and format adapters. Product
headers, presets, artwork and product-only tests belong in consuming projects.
Before adding a public contract, search the SDK, its help and tests, explain why
an existing primitive is insufficient, and name independent consumers.

Register public headers in the consumption census. Describe shared control
routing with the existing host, gesture and instrument-event contracts, update
indexed help, and test consumers against an installed SDK. Check the committed
range from the repository root:

```bash
python3 tools/scripts/sdk_public_surface_check.py --base origin/main --candidate HEAD
```

The checker covers `.h`, `.hpp` and `.inc` files under public include roots. It
rejects nonregular files, symlinks, byte-for-byte duplicate headers, and new
headers in test or example directories. Registered roots are compared with the
consumption census; names must be unique on case-insensitive volumes and a file
cannot also be a parent directory.

A reviewed policy may register roots and product terms. Later changes cannot
remove the policy, narrow its roots, weaken its vocabulary or add census
exceptions. Reviewers still check semantic overlap, product details, control
mappings and installed package contents.
