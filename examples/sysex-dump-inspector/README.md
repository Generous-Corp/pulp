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
0. Use `./--compare` or `./--extract` to inspect a file with either reserved
name. Tests use Python 3.7 or newer. Configure with `-DBUILD_TESTING=OFF` to
build just the inspector.

Apps can call `pulp::midi::SysexDumpView::parse` on bytes they already own.
A successful view visits complete frame spans in file order and preserves
exact bytes. Keep the original bytes alive and unchanged while using the view.

## Save a dump from CoreMIDI input

The inspector also provides a bounded one-message capture on platforms whose
installed MIDI backend delivers SysEx callbacks:

```sh
build/sysex-inspector/pulp-sysex-inspect --capture <input-port-id> backup.syx 30000
```

The command selects the exact online input ID, waits for one complete message,
and publishes `backup.syx` only after framing validation. The timeout defaults
to 30 seconds and is capped at one hour. A timeout, disconnect, queue/frame
overflow, malformed payload, or an existing destination leaves no replacement
file. Publication uses the same owner-only directory and no-replace checks as
frame extraction.

On macOS, register `MidiInput::set_sysex_callback` before opening the selected
CoreMIDI input by port ID. Each completed SysEx7 message from that input arrives
as a payload without `F0` or `F7`. Its timestamp is the completion packet's
CoreMIDI host time in seconds. The CoreMIDI input reassembler drops payloads
over 64 KiB before invoking the callback.

In the callback, copy the payload and timestamp into a preallocated, bounded
queue. Leave room for both framing bytes within `SysexDumpLimits::max_frame_bytes`.
If a message exceeds that limit or the queue is full, count it as dropped so
the capture can report the loss.

On a worker or control thread, prefix each payload with `F0`, append `F7`, and
concatenate the frames in capture order. Apply `max_file_bytes` and `max_frames`
as you assemble the dump. On the control thread, check `is_open()` to detect
endpoint loss and call `close()` to stop and drain callbacks before examining
the final queue. Treat a reopened input as a new capture.

Publish a single-message backup only after receiving the expected message.
For a bank, use the device protocol's expected count, final message, or other
explicit completion signal. CoreMIDI's input callback reports complete frames
only. A partial or oversized message may disappear before it reaches the
callback, so silence and a successful `SysexDumpView::parse` cannot establish
that the whole bank arrived. Cancel the backup on a disconnect, queue loss,
or a timeout before the completion condition. Validate the collected bytes
with `SysexDumpView::parse` before writing the `.syx` file. Store timestamps
separately if needed, for example by frame number in a sidecar file.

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
including F0 and F7, to a new file after validating the whole dump. It writes
to an owner-only staging file and publishes the complete frame with a hard
link. An existing destination is never overwritten. Choose a readable
directory you own with write access restricted to your account by its
permissions and ACL.
On macOS, extraction stages next to the destination on local APFS with
ownership enabled and rejects file-inheritable ACL grants. On Linux, extraction
uses an anonymous file on ext, XFS, Btrfs or tmpfs with `O_TMPFILE` support and
publishes through `/proc/self/fd`. Choose a destination on a supported
filesystem when working with dumps on other mounts. Inspect and compare remain
available on Windows.

Successful extraction exits 0. A malformed frame-number argument or missing
argument exits 2. A valid frame number outside the dump, a failed write, or
a destination conflict exits 1. On macOS, if publication succeeds but staging
cleanup fails, extraction exits 4 and identifies the leftover staging file
on standard error. An unpublished extraction with a cleanup failure also
reports the leftover file and exits 1.

Set `PULP_SYSEX_TEST_DIR` to a writable directory on a supported filesystem
to choose where CTest stages its extraction fixtures.

On macOS, pass either of these optional directories to exercise volume refusal.
Set `PULP_SYSEX_TEST_NOOWNERS_DIR` to a writable directory on a volume with
ownership disabled, or `PULP_SYSEX_TEST_HFS_DIR` to one on an HFS+ volume with
ownership enabled.

On Linux, set `PULP_SYSEX_TEST_REMOTE_DIR` to a writable directory on an
unsupported mount to test refusal there. Set `PULP_SYSEX_TEST_STRACE` to a
`strace` executable with fault injection support to check writeback failures
before publication.
