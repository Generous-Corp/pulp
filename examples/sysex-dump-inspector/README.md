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

## Save a dump from CoreMIDI input

On macOS, register `MidiInput::set_sysex_callback` before opening the selected
CoreMIDI input by port ID. Each completed SysEx7 message from that input arrives
as a payload without `F0` or `F7`. Its timestamp is the completion packet's
CoreMIDI host time in seconds. Both are
defined by `ump_sysex7_reassembler.hpp` (the emit callback receives the payload
without framing) and `coremidi_device.mm` (the timestamp comes from the packet
that completes the message). CoreMIDI
drops a message above 64 KiB (the reassembler's default ceiling) before the
callback runs, so your drop counter cannot see it; treat a capture as complete
only when your devices send smaller messages.

In the callback, copy the payload and timestamp into a preallocated, bounded
queue. Leave room for both framing bytes within `SysexDumpLimits::max_frame_bytes`.
If a message exceeds that limit or the queue is full, count it as dropped so
the capture can report the loss.

On a worker or control thread, prefix each payload with `F0`, append `F7`, and
concatenate the frames in capture order. Apply `max_file_bytes` and `max_frames`
as you assemble the dump. Validate the completed bytes with
`SysexDumpView::parse` before writing the `.syx` file. Store timestamps separately,
for example by frame number in a sidecar file.

## Compare and extract frames

```sh
build/sysex-inspector/pulp-sysex-inspect --compare before.syx after.syx
build/sysex-inspector/pulp-sysex-inspect --extract backup.syx 2 selected.syx
```

Comparison validates both dumps before reporting. It compares corresponding
frames byte for byte in file order and prints changed or unmatched frames as
tab-separated rows. Offsets are zero-based within each file. The first
differing byte is zero-based within the framed message. Identical dumps exit
0 with only the header. Valid dumps with differences exit 3. Read or
validation failures exit 1 with no comparison report and identify the left
or right input.

Extraction takes a one-based frame number and writes its original bytes,
including F0 and F7, to a new file after validating the whole dump. It
exclusively creates an owner-only staging file next to the destination and
publishes the complete frame with a hard link. An existing destination is
never overwritten. Use a directory you own, on a POSIX filesystem that
supports hard links. Choose a directory with write access restricted to your
account by its permissions and ACL. The directory also needs read permission for you, because extraction opens it as a handle. On macOS, extraction requires a volume
that enforces ownership and rejects file-inheritable ACL grants. HFS-family
destinations are excluded because macOS can report their stored `_unknown`
owner as the caller. Only local APFS volumes are accepted. On Linux, the destination must
be on ext4, XFS, Btrfs or tmpfs, whose permissions the tool can verify; network
and FUSE mounts are refused. Other platforms cannot extract. Inspect and compare remain available on Windows. To inspect a file literally named `--compare` or `--extract`, pass it as
`./--compare` or `./--extract`.

Successful extraction exits 0. A malformed frame-number argument or missing
argument exits 2. A valid frame number outside the dump, a failed write, or
a destination conflict exits 1. If publication succeeds but staging
cleanup fails, extraction exits 4 and identifies the leftover staging file
on standard error. An unpublished extraction with a cleanup failure also
reports the leftover file and exits 1.

The macOS test suite accepts two optional directories when running CTest.
Set `PULP_SYSEX_TEST_NOOWNERS_DIR` to a writable directory on a volume with
ownership disabled, or `PULP_SYSEX_TEST_HFS_DIR` to one on an HFS+ volume with
ownership enabled.
