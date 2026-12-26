# Private A2 provider integration status

This bounded base adds the deterministic `A2CpuReference`, the private WGSL
shader-plan invariants, and a provider-owned CPU fallback with persistent causal
state. The registered execution-proof suite checks deterministic output,
multi-block lifecycle, and stream ordering. It does not execute Dawn or Metal,
establish realtime behavior, or establish eligibility.

The next provider seam is currently blocked at the source level. The repository
now has an `A2ProgramSpec`, `A2ShaderPlan`, and CPU fallback, but
`DawnSharedIoProvider` can allocate its fixed input/output slot resources and can
dispatch a prepared program with staged readback only for its existing
`SharedIoConvolutionProgramSpec` and `WavenetProgramSpec` variants.
`submit_impl()` selects those plans by an internal kind and otherwise dispatches
the provider's fixed identity pipeline. The Dawn provider still has no A2
program variant, persistent history allocation, A2 bind-group construction, or
provider submit kind that can connect `A2ShaderPlan` and `kA2Wgsl` to the
existing slot lifecycle.

Adding that connection safely requires a separate private `DawnSharedIoProvider`
program variant that owns the weight/parameter/history buffers, creates one
bind group per slot, validates slot byte sizes before allocation, and selects
the A2 dispatch while retaining the existing terminal/readback path. Reusing
the generic identity pipeline would silently execute the wrong shader. Reusing
the WaveNet plan would alias incompatible history layouts. Dawn implementation,
Metal execution, and any diagnostic readback remain deferred to that follow-up.

The next provider implementation must use the governed SDK selection and retain
the existing hash validation. No local SDK path is part of this contract.
