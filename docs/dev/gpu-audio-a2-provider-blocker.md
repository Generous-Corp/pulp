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
It prepares two staged slots at block size 64, submits overlapping blocks,
compares three ordered blocks against the scalar oracle, rejects a sequence
gap without contaminating the stream, reads the device position, resets history
and position, and proves a fresh block after reset. The retained Release proof
used Dawn revision `34b40be8613254ef6e726db2c1f856707f9fbfb5` and archive
SHA-256 `dd3b0b925d35c05198e8a0b322cc8cd665c003b50a4072058d69796b67fdf060`.

Residual work remains deliberately private. The A2-specific fault matrix for
loss, staged map cancellation, history-fence failure, and drain quarantine
needs a separate adversarial pass. A public A2 session or dispatcher, realtime
qualification, and product eligibility are deferred. The existing CPU fallback
and generic Dawn conformance tests remain the fallback and provider lifecycle
receipts for this stage.
