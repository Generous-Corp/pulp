# G-11 recording and atomic sample publication

`examples/g11-recording-publication` is the G-11 live sampling boundary
fixture. It uses only installed public headers and libraries:

1. A `SignalGraph` input feeds a `Processor` whose `process()` calls
   `RealtimeSampleRecorder::process()` and copies the input to the graph output.
2. A queued `Start` command with a fixed frame bound ends in the recorder's
   `Completed` state. The callback never opens a file or publishes a sample
   slot.
3. After graph processing stops, the control side calls
   `publish_completed_recording_to_slot()`. `SampleSlotBank` copies the complete
   recording into a prepared slot and publishes a generation-tagged immutable
   `PublishedSampleView`.
4. A second graph owns a `Processor` that snapshots the published view during
   `prepare()`, then reads it with `LoopPlaybackCursor` and `LoopReader` in the
   callback. The view is retained until the graph stops and the generation is
   acknowledged.

## Capture a take after an onset

The same example includes an armed capture target, `pulp-triggered-take`.
Use `pulp::audio::TriggeredTake` to select an absolute frame range with
pre-roll and a sustained-quiet stop. Give it per-frame onset and quiet
decisions from your detector and retain the corresponding audio in
`RollingAudioCaptureBuffer`. On completion, stop writing to that buffer.
After processing stops, copy the retained range and publish it through
`SampleSlotBank` on the control side. The fixture verifies exact PCM for
both direct and SignalGraph-routed input across two block schedules.

An app with a live recorder can project take status through its registered
host's control operation. Read a bounded snapshot on the control side and
bridge any UI or broker commands through the app's existing thread-safe
handoff to the recorder. The example runs offline.
[Build and run the example](../../examples/g11-recording-publication/README.md#armed-recording-with-pre-roll) · [Capability control](../reference/capability-control.md)

## Acceptance evidence

The consumer renders 64 known input frames under both a regular 16/16/16/16
schedule and an irregular 7/13/5/19/3/11/6 schedule. An independent scalar
sine oracle checks every captured and played sample. The same run checks
invalid recorder configuration, an idle stop refusal, reset, completed-state
publication, republication, and generation validity. Three planted controls
feed a real defect to the same oracle and pass only when it is rejected (each
prints `G11 planted defect detected: <control>`, which CTest requires):

- `--planted-wrong-buffer` reads the replacement buffer where the recorded take
  is expected.
- `--planted-timing` shifts the rendered stream by one frame.
- `--planted-stale-publication` keeps reading through the retired view after
  a replacement is published; the bank must refuse it.

The focused CMake registration is isolated in
`test/cmake/g11_recording_publication_tests.cmake`; the static sample-region
cookbook remains a separate recipe and is not reused as recording evidence.

## Record passes into Timeline take lanes

For an editable Timeline session, prepare a `pulp::playback::RecordingCoordinator`
with enough capture slots for the passes awaiting commit. Start a loop-enabled
capture session against the matching transport loop. Each wrap seals the current
pass, and stopping seals any remaining audio. Drain the completion events on
the control thread. For each loop completion, call `commit_take()` with a new
lane ID, take ID and asset ID and set `create_take_lane`. The media is staged
before the asset and its one-take lane are added in a single document
transaction.

Set a track's optional `monitor_mode` to `Off`, `Input` or `Auto`. Input
always feeds the software monitor, Off disables it, and Auto feeds it on an
armed track when stopped or while the recording session is active. The pure
`monitor_track_input()` function is available to host code. The host owns
hardware direct monitoring and playback routing.

By default, the coordinator subtracts the sum of the calibrated input and
output device paths from the captured position. These paths include reported
safety offsets and I/O buffers. Graph processing latency is excluded.
Input-aligned timestamp sources can select `InputOnly`. When compensation
crosses timeline zero, the coordinator trims the leading audio by the amount
that would fall before zero.

## Boundary

This fixture proves deterministic offline graph capture, stopped control-side
publication, immutable generation reads, and captured-sample playback. It does
not establish audio-device permissions, callback file I/O, realtime deadline
margins, graph serialization of a `Processor` node, or a complete production
sampler. Those claims require separate contracts and receipts.
