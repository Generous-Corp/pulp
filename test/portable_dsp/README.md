# Portable DSP corpus

`pulp-dsp-corpus` runs numerical audio checks without a device, window, Catch2,
or downloaded assets. It uses Pulp's FIR, biquad and buffer-mixing code and the
existing deterministic signal generators. It changes no processor behavior.

Build from the repository root:

```sh
cmake -S test/portable_dsp -B build-corpus -G Ninja -DCMAKE_BUILD_TYPE=Release
tools/ci/governed-build.sh cmake --build build-corpus --target pulp-dsp-corpus
ctest --test-dir build-corpus --output-on-failure
```

The normal desktop test tree also registers both corpus tests. The standalone
project avoids that tree's mobile exclusions. A toolchain can compile it for
other systems; compilation alone does not establish execution. Cross runners
can use `CMAKE_CROSSCOMPILING_EMULATOR`. Mobile launch and Wasm execution need
platform-specific integration; this directory does not provide it.

`PULP_SIMD_BACKEND` selects the existing compiled kernel backend. Standalone
builds use Accelerate on Apple and scalar elsewhere unless a parent supplies
Highway. An unavailable explicitly requested backend fails configuration.
For the scalar kernel run, configure another directory with
`-DPULP_SIMD_BACKEND=scalar`. Biquad cases use the mono block path; a kernel
backend result does not certify stereo vector lanes or FFT backends.

Standard output is CSV with a row for each test, stimulus and sample rate.
Each row identifies the system, target architecture and compiled kernel
backend, plus status, maximum absolute error, limit and skip reason. Rates are
44100, 48000, 96000 and 192000 Hz. Rate-independent FIR and mixing cases use
those same rate-labelled stimuli. No case silently skips: the current corpus
has no optional cases, so skip reasons are empty and the summary reports zero
skips. Exit 0 means all cases passed, 1 means numerical failure, and 2 means
invalid arguments or an incomplete run. An absent run is never a pass.

The impulse, sine, silence and seeded-noise cases compare FIR output with a
direct double-precision convolution, and mixing with scalar arithmetic.
Biquad sine gain is compared with the analytic response of its installed
coefficients after a settling interval. Reset replay is exact. Partition
checks include empty calls, one sample, changing block lengths and a short
final block. FIR comparisons allow rounding; biquad noise partitioning is
exact, while decaying tails allow the existing tiny state-snap difference.
NaN and infinity checks require finite recovery after reset, not automatic
sanitization. Non-finite comparisons fail the numerical oracle.

The assertions follow `test_fir_filter.cpp`, `test_simd.cpp` and
`test_biquad.cpp`. They supplement those larger suites. The corpus does not
measure allocation, locks, alias rejection, latency or listening quality.
Signal generation and reporting allocate and run outside audio callbacks.

`--inject-coefficient-error` changes one FIR coefficient only in this test
runner. The independent reference stays unchanged. The rejection test requires
exit 1 and the expected impulse failure, so a crash or a missing executable
cannot count as successful fault detection. It also requires unknown options
to return exit 2.
