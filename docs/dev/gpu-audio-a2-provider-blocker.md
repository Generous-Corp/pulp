# Private A2 provider integration status

The provider-owned A2 seam is implemented, while GPU execution remains bounded
by the authenticated Dawn/Metal provider available on the host. The registered
tests cover deterministic CPU reference output, shader-plan invariants, and WGSL
source presence, plus a CPU-provider lifecycle/parity path.

`DawnSharedIoA2Program` now copies the descriptor into a provider-owned
`Impl::A2Plan`. The plan owns the five-binding pipeline, immutable weights,
read/write stream position, persistent per-stream history, and one bind group
per arena slot. `submit_impl()` selects it with a dedicated submit kind while
retaining the existing terminal, staged-readback, device-loss, and retirement
machinery.

`reset_a2_history()` clears the Dawn provider-owned state and seeds the next
position only at a quiescent boundary. The CPU provider uses the same
`A2CpuReference` state machine as an explicit fallback, and resets that state
when a program is prepared again. The CPU fallback does not expose a runtime
reset API in this milestone, so callers must release and re-prepare it before
starting a new stream position. The tests do not claim realtime
behavior. Any diagnostic readback remains host-side and blocking, and is not an
audio-thread execution proof. This checkout lacks the authenticated Dawn/Metal
provider, so its Dawn translation unit was not compiled in the local test run.

The checked SDK directory for the next configure is
`~/.pulp/sdk/1.309.0`. Hash validation remains unchanged.
