# Denormal protection hardening plan

Status: implementation in progress on `dsp/denormal-hardening-20261130`.

## Scope and evidence

The current policy has two complementary mechanisms.

* `ScopedFlushDenormals` changes MXCSR.FTZ on x86-64 and FPCR.FZ on GNU/Clang
  AArch64, then restores the exact saved register value. Unsupported targets
  use a no-op scope and rely on `snap_to_zero`.
* `snap_to_zero` is a `1e-15` thresholded scalar or buffer helper. Recursive
  DSP uses it where a callback-wide hardware mode is unavailable or where a
  state must be bounded explicitly.

Existing live coverage includes the format callbacks, standalone host, graph
worker pool, LV2 entry, and the neural shadow worker. Existing tests cover
nested scopes, exact restoration, arithmetic flushing, the snap-disabled null
reference, and callback observations in CLAP.

The audit found several concrete entry-point gaps. `audio::offline_render`,
`format::OfflineRenderHost::render`, `HeadlessHost`'s direct f32/f64 process
seams, `NativeCoreProcessor::process`, public `SignalGraph` snapshot paths,
and direct `GraphRuntimeExecutor` entry points invoked arbitrary or third-party
DSP without a callback-wide numeric guard. This left offline, headless,
native-core, and direct graph callers dependent on every processor remembering
`snap_to_zero`.

The same audit found the WAM adapter's processor and chain bridges do not add a
scope. WebAssembly currently uses the no-op implementation, so this is a
coverage/documentation gap rather than a claim that Wasm has hardware FTZ. It
remains a follow-up with a Wasm software-fallback test and a native cross-build
check before changing that adapter.

The audit did not find evidence that adding DAZ unconditionally is portable.
The current x86 implementation intentionally sets FTZ only because DAZ is not
valid on every MXCSR implementation without an MXCSR_MASK capability probe.
The current AArch64 inline assembly is valid for Apple Silicon and GNU/Clang
Linux/Android. MSVC ARM64 and WebAssembly have no equivalent implementation in
this header and must continue to use software snapping until a supported,
tested intrinsic or Wasm SIMD policy is established.

## Prioritized decisions

| Priority | Decision | State |
| --- | --- | --- |
| P0 | Guard public offline, headless, native-core, SignalGraph snapshot, and direct GraphRuntimeExecutor CPU entry points with one outer `ScopedFlushDenormals` scope. | Implemented in this branch |
| P0 | Add tests that observe hardware flush mode inside offline callbacks and verify exact restoration afterward. | Implemented in this branch |
| P1 | Keep DAZ opt-in only after a per-target capability probe and a real-time-safe cached result. Do not add an unconditional DAZ write. | Deferred, evidence required |
| P1 | Add a supported MSVC ARM64 implementation only with a compile-and-runtime probe on Windows ARM64. | Deferred, platform lane required |
| P1 | Treat WebAssembly as software-fallback coverage. Add a Wasm test lane that proves `snap_to_zero` and does not claim hardware FTZ. | Deferred, Wasm lane required |
| P1 | Audit WAM processor and chain bridges against the same callback boundary. Add a no-op-safe scope or explicit software-fallback contract after the Wasm lane exists. | Deferred, follow-up |
| P2 | Add a repeatable release benchmark for silent blocks, long decays, and feedback-heavy DSP. Keep timing results as receipts with host, compiler, block size, and iteration count. | Planned |

## Acceptance criteria

### Implemented slice

1. The offline callback and `Processor::process` observe
   `denormals_are_flushed() == true` whenever the target reports
   `kHardwareFlushSupported`.
2. The caller's exact floating-point mode is restored after a successful
   render and after an exception path.
3. Nested scopes remain unchanged and existing live adapter and graph worker
   tests stay green.
4. No allocation, lock, or per-sample operation is introduced by the guard.

### Deferred portability and performance gates

1. x86-64 DAZ work requires a planted denormal-input control and a negative
   control proving the capability probe refuses unsupported MXCSR bits.
2. ARM64 Windows requires a native compile and an in-scope arithmetic probe.
3. WebAssembly requires a software-fallback test and an explicit absence of a
   hardware-FTZ claim.
4. Release benchmarks must report p50 and p99 block time for silence, a 10 s
   exponential tail, and a feedback-heavy graph. Acceptance is no regression
   above 5% p99 against the recorded baseline on the same host and toolchain,
   with a separate receipt for each architecture.

## Validation log

| Date | Change or check | Result |
| --- | --- | --- |
| 2026-11-30 | Source audit of `denormal.hpp`, `scoped_flush_denormals.hpp`, live adapters, graph workers, and offline paths | Found missing guards in both public offline CPU render entry points |
| 2026-11-30 | Added outer guards to offline, headless, native-core, SignalGraph snapshot, and direct GraphRuntimeExecutor entry points | Release focused build passed |
| 2026-11-30 | Added callback-mode and restoration tests for offline, headless f32/f64, native-core, processor-block, graph-executor, and SignalGraph paths | Pending focused rebuild after reviewer repair |
| 2026-11-30 | Ultra adversarial review | Found the headless/native-core/SignalGraph gaps and the DAZ/Wasm test limitations. Follow-up guards added |
| 2026-11-30 | Structured autoreview helper | Could not run because the local Codex auth endpoint returned HTTP 401. A manual exact-diff adversarial pass checked guard scope, nesting, exception unwinding, unsupported-target behavior, and focused controls |
| 2026-11-30 | Cross-platform validation | Pending CI. Local host is macOS; no ARM64 Windows or Wasm receipt available yet |
| 2026-11-30 | Release denormal latency benchmark | Pending. No timing claim is made from unit-test wall-clock measurements |

## Adversarial review gate

Before opening a PR, review this diff at the exact head with a fresh context.
The reviewer must check exception restoration, nested scopes, callback re-entry,
unsupported-target behavior, and whether the tests can pass without actually
observing the guarded region. A green focused test is insufficient without the
negative controls and cross-platform compile evidence listed above.
