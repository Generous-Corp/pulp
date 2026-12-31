# Portable DSP corpus

`pulp-dsp-corpus` runs numerical audio checks without a device, window, Catch2,
or downloaded assets. It uses Pulp's FIR, biquad, FFT, half-band and buffer-mixing
code and the existing deterministic signal generators. It changes no processor behavior.

Build from the repository root:

```sh
cmake -S test/portable_dsp -B build-corpus -G Ninja -DCMAKE_BUILD_TYPE=Release
tools/ci/governed-build.sh cmake --build build-corpus --target pulp-dsp-corpus
ctest --test-dir build-corpus --output-on-failure
```

The normal desktop test tree also registers both corpus tests. The standalone
project avoids that tree's mobile exclusions. A toolchain can compile it for
other systems; compilation alone does not establish execution. Cross runners
can use `CMAKE_CROSSCOMPILING_EMULATOR`. Mobile launch needs platform-specific
integration. Node execution is described below.

`PULP_SIMD_BACKEND` selects the existing compiled kernel backend. Standalone
builds use Accelerate on Apple and scalar elsewhere unless a parent supplies
Highway. An unavailable explicitly requested backend fails configuration.
For the scalar kernel run, configure another directory with
`-DPULP_SIMD_BACKEND=scalar`. Biquad cases use the mono block path; a kernel
backend result does not certify stereo vector lanes or optional FFT backends.
The corpus pins the built-in FFT for native/Wasm comparisons.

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
measure allocation, locks, latency or listening quality.
Signal generation and reporting allocate and run outside audio callbacks.

`--inject-coefficient-error` changes one FIR coefficient only in this test
runner. The independent reference stays unchanged. The rejection test requires
exit 1 and the expected impulse failure, so a crash or a missing executable
cannot count as successful fault detection. It also requires unknown options
to return exit 2.

## Node WebAssembly

Use the existing Emscripten toolchain and Node; no browser or audio device is used.
Build a native scalar reference first, then the same corpus as WebAssembly:

```sh
cmake -S test/portable_dsp -B build-corpus-scalar -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DPULP_SIMD_BACKEND=scalar
tools/ci/governed-build.sh cmake --build build-corpus-scalar --target pulp-dsp-corpus
emcmake cmake -S test/portable_dsp -B build-corpus-wasm -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DPULP_SIMD_BACKEND=scalar \
  -DPULP_CORPUS_NATIVE="$PWD/build-corpus-scalar/pulp-dsp-corpus"
tools/ci/governed-build.sh cmake --build build-corpus-wasm --target pulp-dsp-corpus
ctest --test-dir build-corpus-wasm --output-on-failure
```

Emscripten builds a `.js` launcher and `.wasm` module. CTest uses Node for both
normal execution and deliberate numerical faults. Exceptions remain enabled so
an incomplete run returns an error. Without `PULP_CORPUS_NATIVE`, the numerical
and fault tests still run, but cross-platform sample parity is not registered.

The built-in FFT checks real and complex round trips at sizes 2, 64 and 512,
and compares forward bins with a double-precision direct DFT (absolute error
at most 1e-5). Half-band decimation measures passband gain and stopband RMS
below -90 dB at four normalized frequencies. Reset and uneven block schedules
must preserve output, including zero-length calls and a final short block.
These cases run at all four corpus rates; resampling rates label the input.

`--samples` emits samples for native/Wasm comparison. The Node comparison
requires every expected row, finite values, successful exits and zero skips.
It compares FFT round trips, half-band output and a FIR/biquad chain with blocks
of 1, 7, 64, 513 and 2053 samples. The absolute sample error limit is 2e-6;
bitwise identity across compilers is not promised. It rejects a changed final
sample, missing samples and nonfinite or malformed data.

`--inject-fft-scale-error` doubles the real FFT bins. `--inject-alias-error`
replaces decimation with unfiltered sample dropping. The rejection test requires
each to fail its named numerical check with exit 1. These fixtures change only
test output. This is Node computation proof, not AudioWorklet transport or
browser scheduling proof.
