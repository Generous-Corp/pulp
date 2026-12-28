# Private A2 provider integration status

The contract head supplies the deterministic `A2CpuReference`, the private
`A2ProgramSpec`, and the reset and sequencing safeguards. This successor adds
the bounded Dawn provider seam without adding a public session or dispatcher.
`DawnSharedIoA2Program` copies the validated model descriptor at preparation.
`DawnSharedIoProvider` owns the weights, device position, persistent causal
history, and one validated bind group per live slot. Each binding retains the
physical provider slot and its handle generation, while each wrapper retains
the provider preparation generation for its exact model. A2 submissions use
the existing terminal, staged-readback, device-loss, and physical-drain
machinery.

The earlier `SharedIoArena` and `SharedIoPreparedProgram` session seam remains
the integration point. The arena still supplies slot handles and terminal
tokens, and it drives the existing `submit`, `reprime_when_quiescent`,
`drain`, and `release` phases. The provider generation check makes a direct
provider replacement fail closed for an older wrapper without changing those
session APIs or introducing a public A2 session or dispatcher.

The private WGSL source uses one 64-lane workgroup. Every lane reaches the
storage barriers, each layer publishes its causal ring before its consumers
read it, and the device position advances once per dispatch. `A2ShaderPlan`
reserves power-of-two rings for every layer and the output head. The provider
rejects mismatched slot identity, retired generations, undersized buffers,
sequence gaps, and a second prepared A2 program before it allocates Dawn
resources. Queue-ordered clear and position writes implement the quiescent
history reset seam.

The exact-provider proof is opt-in with `PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF=ON`.
It compares overlapping blocks with the scalar reference, checks the Lite and Full
golden vectors and the first-layer history of both kinds, and proves a fresh
epoch after reset. These cases run on imported and on staged memory. The fault
cases cover rejected dispatches, reset and preparation failures, device loss,
staged map cancellation, history-fence failure, and expired or failed drains.
A block whose predecessor failed never publishes, also on imported memory.
Most of the other fault cases use staged memory only.

Build `pulp-gpu-dawn-shared-io-a2-probe` with the governed build command.
For an owner-run check on a physical Mac, run
`ctest --test-dir build -C Release --no-tests=error -R '^pulp-gpu-dawn-shared-io-a2-required$' -V`.
The identity proof invokes the linked A2 executable once with Catch2 3.16.1 JSON v2
(`--warn NoAssertions --reporter json --out ...`) and no filter. It checks the exact 32-case
inventory and the assertion counts for each section run. Each of the 5,385
assertions must have its own passing row. Per-run, per-case and aggregate
totals must match. When the suite or the pinned Catch2 version changes,
review the case names and counts in `A2_PROOF_CASES` against the source
and a fresh physical run. The verifier never learns expectations from its input.
The ordinary diagnostic may skip when a device is unavailable. Neither
command measures real-time delivery in an audio host.

`GpuA2Session` runs one A2 stream over this provider. It is a diagnostic,
uncalibrated interface: it accepts work without knowing whether the GPU can
meet a realtime deadline.

`GpuNeuralModelRequest::a2_gpu` connects that session to the neural node. The
node uses the GPU only when `a2_calibration` holds a record that was measured
with the same model, SDK commit, Dawn revision, Mac model, macOS build and GPU,
for the same host rate and buffer size, and for at least as many instances. Any
count below four is checked as four. The slowest measured block plus 20 % must
fit in the time that `a2_host` promises. Everything except the GPU name is
checked before a device is opened, and all of it before anything is submitted.

While it runs, every block must also bring its `GpuAudioCallbackTiming` and
have that much time left. A block without timing, with too little time, or with
a late result ends GPU delivery until the next `prepare()`. The CPU model plays
in all these cases, and `GpuNeuralRealtimeNode::a2_status()` names the first
cause.

`pulp-gpu-a2-calibrate` measures a Mac and writes the record. It drives
`GpuA2Session` directly at the host's real callback rate and compares every
block with the CPU model. It fails on staged memory, a missing GPU or a build
without a clean source stamp. It does not measure the node's own worker thread.
While a plug-in runs, the deadline check on each block covers that part.
Every host rate and buffer size is measured with four instances, which stand for
one to four, and every rate also with one, which can be slower than four. If one
instance fails, or was not measured, A2 stays on the CPU model at that rate.

A library built without `PULP_GPU_AUDIO_RELEASE_SOURCE_STAMP` refuses every
record. Each product must qualify its own measured records and verify delivery
through its host before claiming realtime GPU support.
