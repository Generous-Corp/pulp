# Phase 1 local hardware-definition import proof

This optional converter compiles an original local Pencil CSV or Electra One
firmware v3 preset into the Phase 1 `Pulp::device` JSON package shape. It never
opens a MIDI port, sends a device message, executes Lua, reads a network URL, or
follows a path embedded in an input.

The converter requires an explicit SHA-256 pin for the exact input bytes. A
package records the source pin as its revision and keeps the import receipt
separate from the SDK package. Receipts mark `localImport: true` and
`distributionEligible: false` unless a later rights review changes that field.

## Original fixtures

`testdata/aurora.csv` and `testdata/aurora.epr` are independently authored
MIT fixtures. They describe Copper Current Aurora and intentionally contain the
same three numeric mappings.

| mapping | Pencil CSV | Electra v3 | expected |
| --- | --- | --- | --- |
| coarse | CC7 27, range 3–101 | CC7 27, channel 4 | `cc7-27` |
| fine | NRPN MSB 5, LSB 19, range 20–9000 | NRPN 659, 14-bit | `nrpn-659` |
| blend | CC14 MSB 14, LSB 46, range 0–12000 | CC14 14, 14-bit | `cc14-14` |

Pencil does not state NRPN Data Entry width. The receipt preserves the
mapping and leaves that transport detail outside the package.

## Positive and break-confirming proof

From this directory:

```sh
GOTOOLCHAIN=local go test -race -count=1 ./...
GOTOOLCHAIN=local go vet ./...
```

The test suite covers source pinning, deterministic package bytes, both original
formats, canonical address equality, duplicate IDs, malformed CSV fields,
invalid ranges and defaults, unsafe JSON, duplicate JSON fields, unknown
message types, unresolved devices, unsupported Lua, unsupported SysEx and
budget limits.

The break-confirming controls were run with Go overlays and produced a failing
test in each case. Replacing `high*128+low` with `high+low` fails the canonical
Pencil address assertion because 659 becomes 24. Removing the Electra script
rejection fails the `script_body` and `script_hook` negative assertions. The
working tree was restored after each overlay test.

To emit a package and validate it with the SDK loader:

```sh
go build -o build/device-import/pulp-device-import .
build/device-import/pulp-device-import -format pencil-csv \
  -input testdata/aurora.csv -id org.pulp.fixture.aurora \
  -sha256 abf068c7a9187251fec6b4145e7e5923767a5ea4f6215f6e7be5c2c4be3d0bc1 \
  -license MIT -attribution 'Pulp contributors'
```

The SDK consumer receipt was `org.pulp.fixture.aurora cc7=27 nrpn=659 cc14=14`
for both packages. The loader was compiled against the SDK's current
`pulp::device` source. Its local compile probe needed the SDK's in-progress
`max_frames`/`max_bytes` spelling correction, which belongs to that SDK branch.
