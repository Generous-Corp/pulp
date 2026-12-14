# Virtual hardware graph pilot

The pilot is an installed-SDK consumer in
`examples/hardware-graph-virtual-pilot`. It uses only public `audio`, `host`,
and `midi` targets. The graph has a MIDI input, a virtual responder with a
two-channel return, a stereo recorder node, and a stereo output. The exact
route is MIDI channel 2, note 60. A channel-1 injection is the planted
wrong-route control.

The responder is deliberately deterministic so the consumer can compare both
callback partitions and both stereo channels against an independent oracle.
After capture, the control-side publication helper creates an immutable sample
slot. A second graph reads that slot with `LoopPlaybackCursor` and must match
the captured stereo frames exactly.

Run the positive and negative controls with the commands in the example
README. The output receipt records virtual responder routing, stereo capture,
partition invariance, publication, and replay. No physical sends or public API
changes are involved.
