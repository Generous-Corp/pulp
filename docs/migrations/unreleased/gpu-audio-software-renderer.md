---
breaking = false
summary = "GPU audio no longer runs on a software renderer; GpuMultiConvolver::prepare() returns false there"
---

## What changed

GPU audio refuses a device that runs on the CPU, such as WARP on Windows or
lavapipe on Linux. It used to accept one, and the CPU then did the work that the
GPU was meant to take over. This affects machines without a GPU driver. Real GPUs
behave as before.

- `GpuConvolver` uses its CPU path there, and its reason is
  `SoftwareAdapterOnly`.
- `GpuMultiConvolver` has no CPU path, so `prepare()` returns `false` there. Its
  new `gpu_unavailable_reason()` says why. If your plug-in used it on such a
  machine, check the result of `prepare()` and offer another engine.
- `GpuStft`, `GpuSpectralFreeze`, `GpuSpectralMorph` and `GpuSpectralStack`
  report that no GPU is available, as on a machine without one.
- `GpuCompute::capabilities().adapter_type` is `cpu` for WARP. It used to be
  `integrated-gpu`.

A device that you lend from a window's surface does not say what it runs on, so
it is still accepted.

`GpuMultiConvolver` gains a member, so rebuild code that uses it.
