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
To verify its identity on a physical Mac, run
`ctest --test-dir build -C Release --no-tests=error -R '^pulp-gpu-dawn-shared-io-a2-identity$' -V`.
The fixture verifies the binding to the configured provider and the linked
executable. Ninja can recreate either missing receipt. The diagnostic
`pulp-gpu-dawn-shared-io-a2-probe` still permits a skip if the device is
unavailable, so its exit status alone cannot qualify a provider.

The separate `qualify-a2` command defines the evidence contract for an
instrumented probe. It is not registered as a required CTest yet. The
current probe lacks the assertion manifest and cannot qualify. The checker
runs a private copy of the bound probe, checks its hash before and after
execution and requests unfiltered Catch2 3.16.1 JSON v2. It requires 32
cases, 70 distinct section runs and 5,385 passing assertions. It sets
`PULP_A2_ASSERTION_MANIFEST` to a private path for the probe to write each
assertion's line number and original macro text. The checker walks the JSON
sections in execution order and matches each listener row to the source line
of the corresponding assertion before sorting. Missing or misplaced rows,
changed expressions and skipped runs fail qualification.

The independent `A2_PATHS_SHA256` pin covers section names and lines, nested
paths and every passing assertion's source line in order. Loop visits to one
line retain their multiplicity. Case order, run order and checkout prefixes
can vary. Catch2 cannot distinguish two identical visits to the same line.
To revise the pin, review the changed paths against
`test/test_gpu_dawn_shared_io_a2.cpp` and the counts in `A2_PROOF_CASES`.
Compare the sorted trees from two independent physical reports using
`_check_a2_run(case, name)[1]` for each case, then apply `_paths_sha256` to
the mapping from case name to those trees. Check the listener rows against
the same reports. `A2_EXPRESSIONS_SHA256` covers the byte-sorted rows,
including their original line endings and all duplicates. Both runs must
produce identical digests. The verifier never updates
expectations from the evidence under review.
Neither command measures realtime delivery in an audio host.

`GpuA2Session` runs one A2 stream over this provider. It is a diagnostic,
uncalibrated interface: it accepts work without knowing whether the GPU can
meet a realtime deadline.

`GpuNeuralModelRequest::a2_gpu` connects that session to the neural node. The
node by default uses the GPU only when `a2_calibration` holds a record that was measured
with the same model, SDK commit, Dawn revision, Mac model, macOS build and GPU,
for the same host rate and buffer size, and for at least as many instances. Any
count below four is checked as four. The slowest measured block plus 20 % must
fit in the time that `a2_host` promises. Everything except the GPU name is
checked before a device is opened, and all of it before anything is submitted.

`a2_allow_uncalibrated` lets a product offer A2 on the GPU as an experiment
before its machines are measured. It replaces the record and nothing else:
shared memory, stated callback times and the deadline check on each block still
apply, and the CPU model still takes over. `a2_status().calibrated` tells the
two cases apart. Set it only for a control that the user turns on, and do not
call the result realtime.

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
instance fails, or was not measured, A2 stays on the CPU model at that rate
unless the product set `a2_allow_uncalibrated`.

A library built without `PULP_GPU_AUDIO_RELEASE_SOURCE_STAMP` refuses every
record. Each product must qualify its own measured records and verify delivery
through its host before claiming realtime GPU support.
