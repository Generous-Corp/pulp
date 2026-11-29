# Inspect a raw SysEx dump

Use this installed SDK example to identify the messages in a backup or check a
dump before importing it into a synth librarian. The inspector reports the
first bad byte or an incomplete frame at the end of the file. An oversized
file reports the first byte beyond the file limit before framing is checked. It does not open
a MIDI endpoint or write to the input file.

```sh
cmake -S examples/sysex-dump-inspector -B build/sysex-inspector -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=/path/to/pulp-sdk
cmake --build build/sysex-inspector
build/sysex-inspector/pulp-sysex-inspect backup.syx
ctest --test-dir build/sysex-inspector --output-on-failure
```

The report is tab-separated and lists the one-based frame number, zero-based
file offset, framed length, payload length, and raw SysEx ID in hex. An ID of
`-` means no complete ID was present. Universal IDs such as `7E` are shown
as bytes. Device-specific checksums and patch contents are outside the framing
contract.

A strict dump contains consecutive complete `F0 ... F7` frames with 7-bit
payload bytes. The example accepts up to 16 MiB per file, 1 MiB per frame and
65,536 frames. An empty or invalid dump exits 1 with a diagnostic on standard
error and no frame report. A usage error exits 2. Successful inspection exits
0. Tests use Python 3. Configure with `-DBUILD_TESTING=OFF` to build just the
inspector.

Apps can call `pulp::midi::SysexDumpView::parse` on bytes they already own.
A successful view visits complete frame spans in file order and preserves
exact bytes. Keep the original bytes alive and unchanged while using the view.
