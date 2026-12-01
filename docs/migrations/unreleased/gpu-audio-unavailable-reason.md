---
breaking = true
summary = "GPU audio: capability reports gain unavailable_reason (default NotPrepared); a hand-built prepared report must now set it; GpuAudioNode appends gpu_unavailable_reason(); adapter facts and a force-unavailable seam"
---

## Breaking changes

- `GpuAudioCapabilityReport` appends `unavailable_reason`
  (`GpuAudioUnavailableReason`). Its default is `NotPrepared`, and
  `validate_gpu_audio_capability()` now rejects a *prepared* report that
  still says `NotPrepared` (`PreparedReasonNotPrepared`). Code that builds a
  prepared report by hand, for example a test fixture, or a report passed to
  `validate_gpu_audio_program()`, fails validation until it sets the field.
  Reports produced by `GpuAudioTransport::capability_report()` and
  `GpuNeuralRealtimeNode::capability_report()` already set it.
- The validator also rejects a prepared GPU kernel reported beside a reason
  that rules a GPU out (`GpuKernelWithUnavailableReason`). It rejects as well
  a named Dawn or Metal provider reported with any reason other than `None`,
  `DeviceLost` or `DeviceInitFailed` (`GpuProviderWithUnavailableReason`).
- `GpuAudioNode` appends the virtual `gpu_unavailable_reason()` (default
  `None`). Existing vtable slots do not move; rebuild against the new headers.

## Migration steps

- Set `report.unavailable_reason = GpuAudioUnavailableReason::None` on any
  prepared report you build by hand for a node that has a GPU provider, or the
  real reason when it does not.
- Treat the GPU as doing the work only when `gpu_kernel_available` is true
  and `unavailable_reason == None`. A node that cannot acquire a GPU keeps its
  path (a `GpuConvolver` still reports `Staged`) and runs its CPU fallback.
- To exercise a CPU fallback on a machine with a GPU, set
  `PULP_GPU_AUDIO_FORCE=unavailable` or use `ScopedGpuAudioForce` in a test
  (`<pulp/gpu_audio/gpu_audio_availability.hpp>`). Application-owned GPU
  nodes should check `forced_unavailable_reason()` before creating a device.
