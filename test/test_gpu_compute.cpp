#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <pulp/render/gpu_compute.hpp>
#include <pulp/render/gpu_surface.hpp>
#include <pulp/signal/convolver.hpp>
#include <pulp/signal/fft.hpp>

#include "../core/render/src/software_adapter.hpp"
#include "support/gpu_software_adapter.hpp"

#include <random>
#include <string>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "support/gpu_device_expectation.hpp"

using namespace pulp::render;
using namespace pulp::signal;

namespace {

// A lane with no compute device must SKIP, out loud, and never `return` — Catch2
// records a bare early return as a PASS, so a GPU-less runner would report this
// whole file green having asserted nothing about GpuCompute at all.
constexpr const char* kNoGpu =
    "no GPU compute device available (Skia/Dawn not built, or no adapter)";

// The maximum-block dispatches (65535 workgroups grid-striding over up to 2^24
// samples) are sized for a hardware GPU. A software adapter (llvmpipe,
// SwiftShader, WARP) runs them on the CPU far past GpuCompute's 2 s blocking
// read-back deadline, so on one the readback fails or the test times out:
// that measures the rasterizer, not the kernel. Those blocks skip on a
// software adapter, saying which one; every smaller route still runs there.
std::string software_adapter(const GpuCompute& compute) {
    return pulp::test::software_adapter_skip_reason(
        compute.capabilities(),
        "the maximum-block grid-stride dispatch outruns the 2 s blocking read-back deadline on a "
        "CPU rasterizer");
}

}  // namespace

TEST_CASE("software adapter classification names CPU rasterizers and spares hardware",
          "[render][gpu][compute]") {
    using Caps = GpuCompute::CapabilityReport;
    auto caps = [](const char* type, const char* name, const char* vendor, const char* arch) {
        Caps c;
        c.backend = "D3D12";
        c.adapter_type = type;
        c.name = name;
        c.vendor = vendor;
        c.architecture = arch;
        return c;
    };
    // WARP reports an integrated adapter class, so only its identity gives it away.
    const auto warp = caps("integrated-gpu", "Microsoft Basic Render Driver", "microsoft", "warp");
    CHECK(pulp::test::is_software_adapter(warp));
    CHECK(pulp::test::is_software_adapter(caps("cpu", "anything", "", "")));
    CHECK(pulp::test::is_software_adapter(caps("unknown", "llvmpipe (LLVM 15)", "mesa", "")));
    CHECK(pulp::test::is_software_adapter(caps("unknown", "lavapipe", "mesa", "")));
    CHECK(pulp::test::is_software_adapter(caps("unknown", "SwiftShader Device", "google", "")));
    CHECK_FALSE(
        pulp::test::is_software_adapter(caps("integrated-gpu", "Apple M3 Max", "apple", "metal3")));
    CHECK_FALSE(pulp::test::is_software_adapter(
        caps("discrete-gpu", "NVIDIA GeForce RTX 4090", "nvidia", "ada")));
    CHECK_FALSE(pulp::test::is_software_adapter(caps("unknown", "", "", "")));

    CHECK(pulp::test::software_adapter_skip_reason(warp, "tolerance")
              .find("Microsoft Basic Render Driver") != std::string::npos);
    CHECK(pulp::test::software_adapter_skip_reason(caps("discrete-gpu", "NVIDIA", "nvidia", "ada"),
                                                   "tolerance")
              .empty());
}

// ── Correctness Tests ───────────────────────────────────────────────────────

TEST_CASE("GpuCompute factory returns non-null", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
#if defined(PULP_HAS_SKIA)
    REQUIRE(compute != nullptr);
#else
    REQUIRE(compute == nullptr);
#endif
}

TEST_CASE("A software adapter is known by its ids when it calls itself a GPU",
          "[render][gpu][compute]") {
    using pulp::render::detail::is_software_adapter;
    STATIC_CHECK(is_software_adapter(false, 0x1414, 0x8c)); // WARP, "integrated"
    STATIC_CHECK(is_software_adapter(true, 0x10005, 0));    // lavapipe
    STATIC_CHECK_FALSE(is_software_adapter(false, 0x8086, 0x8c));
    STATIC_CHECK_FALSE(is_software_adapter(false, 0x1414, 0x8d));
    STATIC_CHECK_FALSE(is_software_adapter(false, 0x106b, 0));
}

TEST_CASE("GpuCompute standalone initialization", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute)
        pulp::test::gpu_unavailable(kNoGpu);

    bool ok = compute->initialize_standalone();
    if (!ok) {
        // No GPU adapter (headless CI) — graceful failure
        REQUIRE_FALSE(compute->is_initialized());
        return;
    }

    REQUIRE(compute->is_initialized());

    // An adapter whose name says software renderer is not reported as a GPU.
    const auto caps = compute->capabilities();
    if (pulp::test::is_software_adapter(caps))
        CHECK(caps.adapter_type == "cpu");
}

TEST_CASE("GpuCompute rejects a shared Dawn null adapter",
          "[render][gpu][compute]") {
    auto surface = GpuSurface::create_dawn();
    auto compute = GpuCompute::create();
    if (!surface || !compute)
        SKIP("Dawn GPU compute support is not compiled into this build");

    GpuSurface::Config config;
    config.width = 16;
    config.height = 16;
    config.backend_preference =
        GpuSurface::AdapterBackendPreference::null_backend;
    if (!surface->initialize(config))
        SKIP("Dawn Null adapter is unavailable on this platform");

    REQUIRE(surface->adapter_info().backend_type == "Null");
    REQUIRE_FALSE(compute->initialize_from_surface(*surface));
    REQUIRE_FALSE(compute->is_initialized());
    REQUIRE_FALSE(compute->capabilities().available);
}

TEST_CASE("GpuCompute magnitude correctness", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t N = 1024;
    std::vector<float> complex_pairs(N * 2);
    std::vector<float> gpu_mag(N);
    std::vector<float> cpu_mag(N);

    // Fill with known values: complex(3, 4) → magnitude 5
    for (uint32_t i = 0; i < N; ++i) {
        complex_pairs[i * 2]     = 3.0f;
        complex_pairs[i * 2 + 1] = 4.0f;
    }

    REQUIRE(compute->compute_magnitude(complex_pairs.data(), gpu_mag.data(), N));

    // CPU reference
    for (uint32_t i = 0; i < N; ++i) {
        float re = complex_pairs[i * 2];
        float im = complex_pairs[i * 2 + 1];
        cpu_mag[i] = std::sqrt(re * re + im * im);
    }

    for (uint32_t i = 0; i < N; ++i) {
        REQUIRE(std::abs(gpu_mag[i] - cpu_mag[i]) < 1e-4f);
    }
}

TEST_CASE("GpuCompute complex multiply correctness", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t N = 512;
    std::vector<float> a(N * 2), b(N * 2), gpu_result(N * 2);

    // (2+3i) * (4+5i) = (2*4 - 3*5) + (2*5 + 3*4)i = -7 + 22i
    for (uint32_t i = 0; i < N; ++i) {
        a[i * 2] = 2.0f; a[i * 2 + 1] = 3.0f;
        b[i * 2] = 4.0f; b[i * 2 + 1] = 5.0f;
    }

    REQUIRE(compute->complex_multiply(a.data(), b.data(), gpu_result.data(), N));

    for (uint32_t i = 0; i < N; ++i) {
        REQUIRE(std::abs(gpu_result[i * 2]     - (-7.0f)) < 1e-4f);
        REQUIRE(std::abs(gpu_result[i * 2 + 1] - 22.0f)  < 1e-4f);
    }
}

// Sizes that are not a multiple of the 256-wide workgroup, so the last
// workgroup is partial. Per-element values differ and the output is prefilled
// with a sentinel, so a dropped or short dispatch cannot match the reference.
TEST_CASE("GpuCompute magnitude and complex multiply at ragged sizes", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    for (uint32_t N : {257u, 1025u}) {
        CAPTURE(N);
        std::vector<float> a(N * 2), b(N * 2);
        for (uint32_t i = 0; i < N; ++i) {
            a[i * 2] = 1.0f + static_cast<float>(i) * 0.01f;
            a[i * 2 + 1] = 2.0f - static_cast<float>(i) * 0.005f;
            b[i * 2] = 0.5f + static_cast<float>(i % 7);
            b[i * 2 + 1] = -1.0f + static_cast<float>(i % 5);
        }

        std::vector<float> mag(N, -777.0f);
        REQUIRE(compute->compute_magnitude(a.data(), mag.data(), N));
        for (uint32_t i = 0; i < N; ++i) {
            const float expected = std::sqrt(a[i * 2] * a[i * 2] + a[i * 2 + 1] * a[i * 2 + 1]);
            INFO("bin " << i);
            REQUIRE(std::abs(mag[i] - expected) < 1e-3f);
        }

        std::vector<float> prod(N * 2, -777.0f);
        REQUIRE(compute->complex_multiply(a.data(), b.data(), prod.data(), N));
        for (uint32_t i = 0; i < N; ++i) {
            const float re = a[i * 2] * b[i * 2] - a[i * 2 + 1] * b[i * 2 + 1];
            const float im = a[i * 2] * b[i * 2 + 1] + a[i * 2 + 1] * b[i * 2];
            INFO("bin " << i);
            REQUIRE(std::abs(prod[i * 2] - re) < 1e-3f);
            REQUIRE(std::abs(prod[i * 2 + 1] - im) < 1e-3f);
        }
    }
}

TEST_CASE("GpuCompute batch magnitude", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t bins = 256;
    constexpr uint32_t frames = 4;
    std::vector<float> complex_data(bins * frames * 2);
    std::vector<float> magnitudes(bins * frames);

    for (uint32_t f = 0; f < frames; ++f) {
        for (uint32_t i = 0; i < bins; ++i) {
            float val = static_cast<float>(f + 1);
            complex_data[(f * bins + i) * 2]     = val;
            complex_data[(f * bins + i) * 2 + 1] = 0.0f;
        }
    }

    REQUIRE(compute->batch_magnitude(complex_data.data(), magnitudes.data(), bins, frames));

    // Frame 0: magnitude should be 1.0, frame 1: 2.0, etc.
    for (uint32_t f = 0; f < frames; ++f) {
        float expected = static_cast<float>(f + 1);
        for (uint32_t i = 0; i < bins; ++i) {
            REQUIRE(std::abs(magnitudes[f * bins + i] - expected) < 1e-4f);
        }
    }
}

TEST_CASE("GpuCompute matches CPU FFT magnitude", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr int fft_size = 1024;
    Fft fft(fft_size);

    // Generate a 440 Hz sine wave at 44100 Hz sample rate
    std::vector<float> audio(fft_size);
    for (int i = 0; i < fft_size; ++i) {
        audio[i] = std::sin(2.0f * 3.14159265f * 440.0f * i / 44100.0f);
    }

    // CPU FFT → complex output
    std::vector<std::complex<float>> freq(fft_size);
    fft.forward_real(audio.data(), freq.data());

    // CPU magnitude
    std::vector<float> cpu_mag(fft_size);
    fft.magnitude(freq.data(), cpu_mag.data(), fft_size);

    // GPU magnitude — convert complex to interleaved pairs
    std::vector<float> complex_pairs(fft_size * 2);
    for (int i = 0; i < fft_size; ++i) {
        complex_pairs[i * 2]     = freq[i].real();
        complex_pairs[i * 2 + 1] = freq[i].imag();
    }
    std::vector<float> gpu_mag(fft_size);
    REQUIRE(compute->compute_magnitude(complex_pairs.data(), gpu_mag.data(), fft_size));

    // Compare
    for (int i = 0; i < fft_size; ++i) {
        REQUIRE(std::abs(gpu_mag[i] - cpu_mag[i]) < 1e-3f);
    }
}

// ── FFT Tests ─────────────────────────────────────────────────────────────

TEST_CASE("GpuCompute FFT forward magnitude matches CPU", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t N = 1024;
    Fft fft(static_cast<int>(N));

    std::vector<std::complex<float>> sig(N);
    for (uint32_t i = 0; i < N; ++i) {
        const float t = static_cast<float>(i);
        const float v = std::sin(2.0f * 3.14159265f * 5.0f * t / N)
                      + 0.5f * std::cos(2.0f * 3.14159265f * 17.0f * t / N);
        sig[i] = std::complex<float>(v, 0.0f);
    }

    std::vector<std::complex<float>> cpu = sig;  // in-place forward
    fft.forward(cpu.data());

    std::vector<float> in(N * 2), out(N * 2);
    for (uint32_t i = 0; i < N; ++i) {
        in[i * 2]     = sig[i].real();
        in[i * 2 + 1] = sig[i].imag();
    }
    REQUIRE(compute->fft_forward(in.data(), out.data(), N));

    // Compare magnitudes (independent of the library's sign convention).
    for (uint32_t i = 0; i < N; ++i) {
        const float gpu_mag = std::sqrt(out[i * 2] * out[i * 2]
                                      + out[i * 2 + 1] * out[i * 2 + 1]);
        const float cpu_mag = std::abs(cpu[i]);
        REQUIRE(std::abs(gpu_mag - cpu_mag) < 1e-2f * (1.0f + cpu_mag));
    }
}

TEST_CASE("GpuCompute FFT impulse and DC", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t N = 256;
    std::vector<float> in(N * 2, 0.0f), out(N * 2, 0.0f);

    // Unit impulse at n=0 → flat spectrum: every bin = (1, 0).
    in[0] = 1.0f;
    REQUIRE(compute->fft_forward(in.data(), out.data(), N));
    for (uint32_t i = 0; i < N; ++i) {
        REQUIRE(std::abs(out[i * 2]     - 1.0f) < 1e-3f);
        REQUIRE(std::abs(out[i * 2 + 1] - 0.0f) < 1e-3f);
    }

    // DC (all ones) → X[0] = (N, 0), all other bins ≈ 0.
    std::fill(in.begin(), in.end(), 0.0f);
    for (uint32_t i = 0; i < N; ++i) in[i * 2] = 1.0f;
    REQUIRE(compute->fft_forward(in.data(), out.data(), N));
    REQUIRE(std::abs(out[0] - static_cast<float>(N)) < 1e-2f);
    REQUIRE(std::abs(out[1]) < 1e-2f);
    for (uint32_t i = 1; i < N; ++i) {
        REQUIRE(std::abs(out[i * 2])     < 1e-2f);
        REQUIRE(std::abs(out[i * 2 + 1]) < 1e-2f);
    }
}

TEST_CASE("GpuCompute FFT round-trip identity", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t N = 512;
    std::vector<float> in(N * 2), fwd(N * 2), back(N * 2);
    for (uint32_t i = 0; i < N; ++i) {
        in[i * 2]     = std::sin(2.0f * 3.14159265f * 7.0f * i / N);
        in[i * 2 + 1] = 0.3f * std::cos(2.0f * 3.14159265f * 3.0f * i / N);
    }
    REQUIRE(compute->fft_forward(in.data(), fwd.data(), N));
    REQUIRE(compute->fft_inverse(fwd.data(), back.data(), N));
    for (uint32_t i = 0; i < N * 2; ++i) {
        REQUIRE(std::abs(back[i] - in[i]) < 2e-3f);
    }
}

TEST_CASE("GpuCompute FFT matches direct DFT (complex, phase-exact)",
          "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr double kPi = 3.14159265358979323846;
    constexpr uint32_t N = 8;

    // Complex input with nonzero real AND imaginary parts so the test would
    // catch a conjugation, a wrong bin permutation, or a sign flip — things
    // the magnitude/impulse/round-trip tests cannot see.
    std::vector<std::complex<float>> x(N);
    for (uint32_t n = 0; n < N; ++n) {
        x[n] = std::complex<float>(0.5f + 0.1f * n, -0.2f + 0.3f * n);
    }

    // Direct DFT with the documented forward convention:
    //   X[k] = sum_n x[n] * exp(-2*pi*i*k*n/N)
    std::vector<std::complex<float>> ref(N);
    for (uint32_t k = 0; k < N; ++k) {
        std::complex<double> acc(0.0, 0.0);
        for (uint32_t n = 0; n < N; ++n) {
            const double ang = -2.0 * kPi * static_cast<double>(k * n) / N;
            acc += std::complex<double>(x[n].real(), x[n].imag())
                 * std::complex<double>(std::cos(ang), std::sin(ang));
        }
        ref[k] = std::complex<float>(static_cast<float>(acc.real()),
                                     static_cast<float>(acc.imag()));
    }

    std::vector<float> in(N * 2), out(N * 2);
    for (uint32_t n = 0; n < N; ++n) {
        in[n * 2]     = x[n].real();
        in[n * 2 + 1] = x[n].imag();
    }
    REQUIRE(compute->fft_forward(in.data(), out.data(), N));

    for (uint32_t k = 0; k < N; ++k) {
        REQUIRE(std::abs(out[k * 2]     - ref[k].real()) < 1e-3f);
        REQUIRE(std::abs(out[k * 2 + 1] - ref[k].imag()) < 1e-3f);
    }
}

TEST_CASE("GpuCompute FFT timed reports true GPU compute time", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t N = 1024;
    std::vector<float> in(N * 2), out(N * 2), ref(N * 2);
    for (uint32_t i = 0; i < N; ++i) { in[i * 2] = std::sin(0.02f * i); in[i * 2 + 1] = 0.0f; }

    // Timed forward must produce the same result as the plain forward.
    REQUIRE(compute->fft_forward(in.data(), ref.data(), N));
    double gpu_us = -123.0;
    REQUIRE(compute->fft_forward_timed(in.data(), out.data(), N, &gpu_us));
    for (uint32_t i = 0; i < N * 2; ++i) REQUIRE(std::abs(out[i] - ref[i]) < 1e-4f);

    const auto caps = compute->capabilities();
    if (caps.timestamp_query) {
        // A resolved timestamp delta is far below the ~ms-scale wall-clock
        // round trip (the readback-dominates finding). Under heavy GPU
        // contention on shared/virtualized runners the two timestamps can
        // coalesce to an unresolved zero delta, so accept 0.0 rather than
        // flaking; still reject a negative non-sentinel value or an absurd
        // magnitude. The FFT-correctness check above is the deterministic
        // signal — this bound only guards the reported timing's sanity.
        REQUIRE(gpu_us >= 0.0);
        REQUIRE(gpu_us < 5000.0);
    } else {
        REQUIRE(gpu_us == -1.0);  // timing unavailable -> sentinel
    }
}

TEST_CASE("GpuCompute multi_convolve_timed matches multi_convolve and reports GPU time",
          "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t N = 2048, NUM_IR = 4;
    std::vector<float> ir_specs(static_cast<size_t>(2) * N * NUM_IR);
    for (size_t i = 0; i < ir_specs.size(); ++i)
        ir_specs[i] = 0.01f * std::sin(0.003f * static_cast<float>(i));
    REQUIRE(compute->prepare_multi_convolution(N, ir_specs.data(), NUM_IR));

    std::vector<float> in(2 * N, 0.0f);
    for (uint32_t i = 0; i < N; ++i) in[2 * i] = std::sin(0.02f * i);
    std::vector<float> pan_l(NUM_IR, 0.6f), pan_r(NUM_IR, 0.4f);
    std::vector<float> ref(2 * N, 0.0f), timed(2 * N, 0.0f);

    // Timed path must produce the SAME stereo output as the untimed path — the
    // timestamp bracket must not perturb the result.
    REQUIRE(compute->multi_convolve(in.data(), pan_l.data(), pan_r.data(),
                                    ref.data(), N, NUM_IR));
    double gpu_us = -123.0;
    REQUIRE(compute->multi_convolve_timed(in.data(), pan_l.data(), pan_r.data(),
                                          timed.data(), N, NUM_IR, &gpu_us));
    for (uint32_t i = 0; i < 2 * N; ++i) REQUIRE(std::abs(timed[i] - ref[i]) < 1e-4f);

    if (compute->capabilities().timestamp_query) {
        // A resolved GPU-busy delta, in µs. Under contention the two timestamps
        // can coalesce to 0; accept that rather than flake, but reject a
        // negative non-sentinel or an absurd magnitude. Output-equality above is
        // the deterministic signal; this only sanity-checks the timing.
        REQUIRE(gpu_us >= 0.0);
        REQUIRE(gpu_us < 100000.0);
    } else {
        REQUIRE(gpu_us == -1.0);  // timing unavailable -> sentinel
    }
}

TEST_CASE("GpuCompute partitioned FDL matches CPU PartitionedConvolver (mono)",
          "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t BLOCK = 256, N = 2 * BLOCK;  // fft size 512
    constexpr uint32_t IR_LEN = 900;                 // -> 4 partitions
    const uint32_t P = (IR_LEN + BLOCK - 1) / BLOCK;

    std::mt19937 rng(0xC0FFEEu);
    std::uniform_real_distribution<float> d(-1.0f, 1.0f);
    std::vector<float> ir(IR_LEN);
    for (auto& v : ir) v = d(rng);

    // Build IR partition spectra with the GPU's OWN forward FFT so the spectral
    // product uses the same convention as the input transform. Each partition:
    // the IR block in the first half of an n-point window, zero-padded, FFT'd.
    std::vector<float> ir_specs(static_cast<size_t>(N) * 2u * P, 0.0f);
    for (uint32_t p = 0; p < P; ++p) {
        std::vector<float> padded(static_cast<size_t>(N) * 2u, 0.0f);
        const uint32_t off = p * BLOCK;
        const uint32_t count = std::min<uint32_t>(BLOCK, IR_LEN - off);
        for (uint32_t i = 0; i < count; ++i) padded[2u * i] = ir[off + i];
        REQUIRE(compute->fft_forward(padded.data(),
                                     ir_specs.data() + static_cast<size_t>(p) * N * 2u, N));
    }
    REQUIRE(compute->prepare_multi_fdl(N, ir_specs.data(), /*num_ir=*/1, P));

    // CPU reference: the shipping partitioned convolver, same IR + block.
    pulp::signal::PartitionedConvolver cpu;
    cpu.load_ir(ir.data(), ir.size(), BLOCK);

    std::vector<float> pan_l{1.0f}, pan_r{1.0f};
    std::mt19937 irng(0xBEEFu);
    double max_dev = 0.0;
    for (int blk = 0; blk < 12; ++blk) {
        std::vector<float> in(BLOCK), cpu_out(BLOCK), gpu_out(2u * BLOCK);
        for (auto& v : in) v = d(irng);
        cpu.process(in.data(), cpu_out.data(), BLOCK);
        REQUIRE(compute->multi_fdl_convolve(in.data(), pan_l.data(), pan_r.data(),
                                            gpu_out.data(), N, 1));
        // pan_l = 1 -> gpu_out L channel is the mono convolution. Skip the first
        // couple of blocks while both delay lines fill.
        if (blk >= 2)
            for (uint32_t i = 0; i < BLOCK; ++i)
                max_dev = std::max(max_dev,
                                   static_cast<double>(std::abs(gpu_out[i] - cpu_out[i])));
    }
    INFO("max |FDL - CPU PartitionedConvolver| = " << max_dev);
    REQUIRE(max_dev < 1e-4);  // observed ~1.3e-5 (GPU-vs-CPU FFT rounding)
}

TEST_CASE("GpuCompute partitioned FDL matches N panned CPU convolvers (multi-IR)",
          "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t BLOCK = 256, N = 2 * BLOCK, NUM_IR = 3, IR_LEN = 700;
    const uint32_t P = (IR_LEN + BLOCK - 1) / BLOCK;

    std::mt19937 rng(0x515151u);
    std::uniform_real_distribution<float> d(-1.0f, 1.0f);
    std::vector<std::vector<float>> irs(NUM_IR, std::vector<float>(IR_LEN));
    for (auto& ir : irs) for (auto& v : ir) v = d(rng);

    // Per-room per-partition IR spectra: layout (r*P + p).
    std::vector<float> ir_specs(static_cast<size_t>(N) * 2u * NUM_IR * P, 0.0f);
    for (uint32_t r = 0; r < NUM_IR; ++r)
        for (uint32_t p = 0; p < P; ++p) {
            std::vector<float> padded(static_cast<size_t>(N) * 2u, 0.0f);
            const uint32_t off = p * BLOCK, count = std::min<uint32_t>(BLOCK, IR_LEN - off);
            for (uint32_t i = 0; i < count; ++i) padded[2u * i] = irs[r][off + i];
            REQUIRE(compute->fft_forward(
                padded.data(),
                ir_specs.data() + (static_cast<size_t>(r) * P + p) * N * 2u, N));
        }
    REQUIRE(compute->prepare_multi_fdl(N, ir_specs.data(), NUM_IR, P));

    // Distinct constant-power pans per room.
    std::vector<float> pan_l(NUM_IR), pan_r(NUM_IR);
    for (uint32_t r = 0; r < NUM_IR; ++r) {
        const float t = static_cast<float>(r) / static_cast<float>(NUM_IR - 1);
        pan_l[r] = std::cos(t * 1.5707963f);
        pan_r[r] = std::sin(t * 1.5707963f);
    }

    std::vector<pulp::signal::PartitionedConvolver> cpu(NUM_IR);
    for (uint32_t r = 0; r < NUM_IR; ++r) cpu[r].load_ir(irs[r].data(), irs[r].size(), BLOCK);

    std::mt19937 irng(0x2323u);
    double max_dev = 0.0;
    for (int blk = 0; blk < 12; ++blk) {
        std::vector<float> in(BLOCK), gpu_out(2u * BLOCK);
        for (auto& v : in) v = d(irng);
        // CPU: sum each room's mono convolution with its pans into L/R.
        std::vector<float> refL(BLOCK, 0.0f), refR(BLOCK, 0.0f), tmp(BLOCK);
        for (uint32_t r = 0; r < NUM_IR; ++r) {
            cpu[r].process(in.data(), tmp.data(), BLOCK);
            for (uint32_t i = 0; i < BLOCK; ++i) {
                refL[i] += pan_l[r] * tmp[i];
                refR[i] += pan_r[r] * tmp[i];
            }
        }
        REQUIRE(compute->multi_fdl_convolve(in.data(), pan_l.data(), pan_r.data(),
                                            gpu_out.data(), N, NUM_IR));
        if (blk >= 2)
            for (uint32_t i = 0; i < BLOCK; ++i) {
                max_dev = std::max(max_dev, static_cast<double>(std::abs(gpu_out[i] - refL[i])));
                max_dev = std::max(max_dev, static_cast<double>(std::abs(gpu_out[BLOCK + i] - refR[i])));
            }
    }
    INFO("max |FDL multi-IR - N panned CPU convolvers| = " << max_dev);
    REQUIRE(max_dev < 1e-4);
}

TEST_CASE("GpuCompute FFT rejects non-power-of-two", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);
    std::vector<float> in(200, 0.0f), out(200, 0.0f);
    REQUIRE_FALSE(compute->fft_forward(in.data(), out.data(), 100));
    REQUIRE_FALSE(compute->fft_inverse(in.data(), out.data(), 100));
}

// ── FFT Benchmark (GPU vs CPU crossover) ─────────────────────────────────────
//
// Measures the current GPU FFT path (upload + log2(N) dispatches + readback)
// against pulp::signal::Fft across sizes, to locate the crossover and quantify
// per-call overhead. Prints a table; asserts only that GPU output is produced
// (no perf assertion — GPU timing is host-load sensitive on shared runners).
// The per-pass-submit overhead this exposes motivates the single-submit FFT
// fusion tracked for the RT transport work.

TEST_CASE("GpuCompute FFT benchmark vs CPU", "[render][gpu][compute][.benchmark]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    const std::vector<uint32_t> sizes = {256, 1024, 4096, 16384, 65536};
    constexpr int iters = 20;

    std::printf("\n");
    std::printf("  FFT: CPU (pulp::signal::Fft) vs GPU (Stockham, single submit + sync readback)\n");
    std::printf("  %8s | %12s | %12s | %14s | %s\n",
                "N", "CPU us", "GPU wall us", "GPU compute us", "winner (wall)");
    std::printf("  ---------+--------------+--------------+----------------+--------------\n");

    for (uint32_t n : sizes) {
        // CPU baseline: complex forward FFT.
        Fft fft(static_cast<int>(n));
        std::vector<std::complex<float>> cbuf(n);
        for (uint32_t i = 0; i < n; ++i) {
            cbuf[i] = std::complex<float>(std::sin(0.01f * i), 0.0f);
        }
        auto cpu_t0 = std::chrono::high_resolution_clock::now();
        for (int it = 0; it < iters; ++it) {
            auto tmp = cbuf;
            fft.forward(tmp.data());
        }
        auto cpu_t1 = std::chrono::high_resolution_clock::now();
        const double cpu_us =
            std::chrono::duration_cast<std::chrono::nanoseconds>(cpu_t1 - cpu_t0).count()
            / 1000.0 / iters;

        // GPU: interleaved input, full forward (upload + dispatches + readback).
        std::vector<float> in(n * 2), out(n * 2);
        for (uint32_t i = 0; i < n; ++i) { in[i * 2] = std::sin(0.01f * i); in[i * 2 + 1] = 0.0f; }
        double gpu_compute_us = -1.0;
        REQUIRE(compute->fft_forward_timed(in.data(), out.data(), n,
                                           &gpu_compute_us));  // warm-up + true GPU time
        auto gpu_t0 = std::chrono::high_resolution_clock::now();
        for (int it = 0; it < iters; ++it) {
            REQUIRE(compute->fft_forward(in.data(), out.data(), n));
        }
        auto gpu_t1 = std::chrono::high_resolution_clock::now();
        const double gpu_us =
            std::chrono::duration_cast<std::chrono::nanoseconds>(gpu_t1 - gpu_t0).count()
            / 1000.0 / iters;

        const double speedup = gpu_us > 0.0 ? cpu_us / gpu_us : 0.0;
        std::printf("  %8u | %12.1f | %12.1f | %14.2f | %s\n",
                    n, cpu_us, gpu_us, gpu_compute_us, speedup > 1.0 ? "GPU" : "CPU");
    }
    std::printf("\n");
}

TEST_CASE("GpuCompute fused convolve vs 3-call readback cost",
          "[render][gpu][compute][.benchmark]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t N = 4096;
    std::vector<float> ir_spec(N * 2, 0.0f);
    for (uint32_t i = 0; i < N; ++i) { ir_spec[i * 2] = 0.5f; ir_spec[i * 2 + 1] = 0.1f; }
    REQUIRE(compute->prepare_convolution(N, ir_spec.data()));

    std::vector<float> in(N * 2), out(N * 2), spec(N * 2), prod(N * 2);
    for (uint32_t i = 0; i < N; ++i) { in[i * 2] = std::sin(0.01f * i); in[i * 2 + 1] = 0.0f; }

    constexpr int iters = 30;
    compute->convolve(in.data(), out.data(), N);  // warm

    auto f0 = std::chrono::high_resolution_clock::now();
    for (int it = 0; it < iters; ++it) compute->convolve(in.data(), out.data(), N);
    auto f1 = std::chrono::high_resolution_clock::now();
    const double fused_us =
        std::chrono::duration_cast<std::chrono::nanoseconds>(f1 - f0).count() / 1000.0 / iters;

    auto t0 = std::chrono::high_resolution_clock::now();
    for (int it = 0; it < iters; ++it) {
        compute->fft_forward(in.data(), spec.data(), N);
        compute->complex_multiply(spec.data(), ir_spec.data(), prod.data(), N);
        compute->fft_inverse(prod.data(), out.data(), N);
    }
    auto t1 = std::chrono::high_resolution_clock::now();
    const double three_us =
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count() / 1000.0 / iters;

    std::printf("\n  Convolution (N=%u): fused 1-readback = %.1f us/block | "
                "3-call (3 readbacks) = %.1f us/block | speedup %.2fx\n",
                N, fused_us, three_us, three_us / fused_us);
}

TEST_CASE("GpuCompute batched convolve matches single", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t N = 256, B = 5;
    std::vector<float> irspec(N * 2);
    for (uint32_t i = 0; i < N; ++i) {
        irspec[i * 2]     = 0.5f * std::cos(0.10f * i);
        irspec[i * 2 + 1] = 0.3f * std::sin(0.07f * i);
    }
    REQUIRE(compute->prepare_convolution(N, irspec.data()));
    REQUIRE(compute->prepare_convolution_batch(N, irspec.data(), B));

    std::vector<float> in(N * 2 * B, 0.0f), out_batch(N * 2 * B, 0.0f);
    for (uint32_t b = 0; b < B; ++b)
        for (uint32_t i = 0; i < N; ++i)
            in[(b * N + i) * 2] = std::sin(0.05f * (i + b * 7));

    REQUIRE(compute->convolve_batch(in.data(), out_batch.data(), N, B));

    // Each batched block must equal the same block run through single convolve().
    for (uint32_t b = 0; b < B; ++b) {
        std::vector<float> single(N * 2, 0.0f);
        REQUIRE(compute->convolve(in.data() + b * N * 2, single.data(), N));
        for (uint32_t i = 0; i < N * 2; ++i) {
            REQUIRE(std::abs(out_batch[b * N * 2 + i] - single[i])
                    < 1e-3f * (1.0f + std::abs(single[i])));
        }
    }

    // Wrong batch count is rejected.
    REQUIRE_FALSE(compute->convolve_batch(in.data(), out_batch.data(), N, B + 1));
}

TEST_CASE("GpuCompute batched convolve isolates batches", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t N = 128, B = 4;
    std::vector<float> irspec(N * 2);
    for (uint32_t i = 0; i < N; ++i) { irspec[i * 2] = 0.7f; irspec[i * 2 + 1] = -0.2f; }
    REQUIRE(compute->prepare_convolution_batch(N, irspec.data(), B));

    // Only batch index 2 has a nonzero input (an impulse). With zero inputs in
    // the other batches, any cross-transform bleed would show as nonzero output
    // there.
    std::vector<float> in(N * 2 * B, 0.0f), out(N * 2 * B, 0.0f);
    in[(2u * N + 0u) * 2] = 1.0f;  // batch 2, sample 0, real
    REQUIRE(compute->convolve_batch(in.data(), out.data(), N, B));

    for (uint32_t b : {0u, 1u, 3u}) {
        for (uint32_t i = 0; i < N * 2; ++i) {
            REQUIRE(std::abs(out[b * N * 2 + i]) < 1e-4f);
        }
    }
    double energy = 0.0;
    for (uint32_t i = 0; i < N * 2; ++i) energy += std::abs(out[2u * N * 2 + i]);
    REQUIRE(energy > 0.1);  // batch 2 actually produced output
}

TEST_CASE("GpuCompute convolve_batch B=1 equals single convolve", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t N = 512;
    std::vector<float> irspec(N * 2);
    for (uint32_t i = 0; i < N; ++i) {
        irspec[i * 2]     = 0.3f * std::cos(0.02f * i);
        irspec[i * 2 + 1] = 0.4f * std::sin(0.03f * i);
    }
    REQUIRE(compute->prepare_convolution(N, irspec.data()));
    REQUIRE(compute->prepare_convolution_batch(N, irspec.data(), 1));

    std::vector<float> in(N * 2), single(N * 2), batched(N * 2);
    for (uint32_t i = 0; i < N; ++i) in[i * 2] = std::sin(0.05f * i);
    REQUIRE(compute->convolve(in.data(), single.data(), N));
    REQUIRE(compute->convolve_batch(in.data(), batched.data(), N, 1));
    for (uint32_t i = 0; i < N * 2; ++i) {
        REQUIRE(std::abs(batched[i] - single[i]) < 1e-4f * (1.0f + std::abs(single[i])));
    }
}

TEST_CASE("GpuCompute batched convolve amortizes readback",
          "[render][gpu][compute][.benchmark]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t N = 2048, B = 16;
    std::vector<float> irspec(N * 2, 0.0f);
    for (uint32_t i = 0; i < N; ++i) { irspec[i * 2] = 0.4f; irspec[i * 2 + 1] = 0.1f; }
    REQUIRE(compute->prepare_convolution(N, irspec.data()));
    REQUIRE(compute->prepare_convolution_batch(N, irspec.data(), B));

    std::vector<float> in(N * 2 * B), out(N * 2 * B), one(N * 2);
    for (uint32_t i = 0; i < N * B; ++i) in[i * 2] = std::sin(0.01f * i);

    constexpr int iters = 10;
    compute->convolve_batch(in.data(), out.data(), N, B);  // warm

    auto s0 = std::chrono::high_resolution_clock::now();
    for (int it = 0; it < iters; ++it)
        for (uint32_t b = 0; b < B; ++b) compute->convolve(in.data() + b * N * 2, one.data(), N);
    auto s1 = std::chrono::high_resolution_clock::now();
    const double single_us =
        std::chrono::duration_cast<std::chrono::nanoseconds>(s1 - s0).count() / 1000.0 / (iters * B);

    auto b0 = std::chrono::high_resolution_clock::now();
    for (int it = 0; it < iters; ++it) compute->convolve_batch(in.data(), out.data(), N, B);
    auto b1 = std::chrono::high_resolution_clock::now();
    const double batch_us =
        std::chrono::duration_cast<std::chrono::nanoseconds>(b1 - b0).count() / 1000.0 / (iters * B);

    std::printf("\n  Convolution (N=%u, batch=%u): single = %.1f us/block | "
                "batched = %.1f us/block | speedup %.2fx\n",
                N, B, single_us, batch_us, single_us / batch_us);
}

TEST_CASE("GpuCompute matmul matches CPU", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t M = 6, K = 4, N = 5;
    std::vector<float> a(M * K), b(K * N), c(M * N, 0.0f), ref(M * N, 0.0f);
    for (uint32_t i = 0; i < M * K; ++i) a[i] = std::sin(0.3f * i) + 0.5f;
    for (uint32_t i = 0; i < K * N; ++i) b[i] = std::cos(0.2f * i) - 0.25f;

    REQUIRE(compute->matmul(a.data(), b.data(), c.data(), M, K, N));

    for (uint32_t r = 0; r < M; ++r)
        for (uint32_t col = 0; col < N; ++col) {
            double acc = 0.0;
            for (uint32_t kk = 0; kk < K; ++kk)
                acc += static_cast<double>(a[r * K + kk]) * b[kk * N + col];
            ref[r * N + col] = static_cast<float>(acc);
        }
    for (uint32_t i = 0; i < M * N; ++i)
        REQUIRE(std::abs(c[i] - ref[i]) < 1e-4f * (1.0f + std::abs(ref[i])));

    REQUIRE_FALSE(compute->matmul(a.data(), b.data(), c.data(), 0, K, N));  // invalid
}

TEST_CASE("GpuCompute additive synth produces the requested partials",
          "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t N = 2048;
    constexpr float SR = 48000.0f;
    constexpr uint32_t K1 = 10, K2 = 20, K3 = 40;  // exact FFT bins (integer cycles)
    std::vector<float> partials = {
        K1 * SR / N, 1.00f, 0.0f,
        K2 * SR / N, 0.50f, 0.0f,
        K3 * SR / N, 0.25f, 0.0f,
    };
    std::vector<float> out(N, 0.0f);
    REQUIRE(compute->additive_synth(partials.data(), out.data(), 3, N, SR, 0.0f));

    std::vector<std::complex<float>> s(N);
    for (uint32_t i = 0; i < N; ++i) s[i] = std::complex<float>(out[i], 0.0f);
    pulp::signal::Fft fft(static_cast<int>(N));
    fft.forward(s.data());
    auto mag = [&](uint32_t k) { return std::abs(s[k]); };

    // Sharp peaks at exactly K1/K2/K3, magnitudes in the amplitude ratio.
    REQUIRE(mag(K1) > 50.0f * mag(K1 + 5));
    REQUIRE(mag(K1) > mag(K2));
    REQUIRE(mag(K2) > mag(K3));
    REQUIRE(std::abs(mag(K2) / mag(K1) - 0.5f) < 0.05f);
    REQUIRE(std::abs(mag(K3) / mag(K1) - 0.25f) < 0.05f);

    REQUIRE_FALSE(compute->additive_synth(partials.data(), out.data(), 0, N, SR, 0.0f));
}

// Guards the block-parallel additive_synth reshape (one workgroup per sample, WG
// lanes tree-reducing the partials sum): numeric parity with a scalar CPU
// reference across partial counts spanning below / at / above the 256-lane
// workgroup, a sample count that is NOT a multiple of the workgroup, both routing
// paths (cooperative vs serial), and run-to-run determinism (the tree reduction
// is fixed-order and atomics-free). The >65535-sample grid-stride path has its
// own case below.
TEST_CASE("GpuCompute additive synth matches a CPU reference across workgroup sizes",
          "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr float SR = 48000.0f;
    constexpr double TWO_PI = 6.28318530717958647692;
    auto cpu_add = [&](const std::vector<float>& parts, uint32_t P, uint32_t s,
                       float t0) {
        const double t = (static_cast<double>(t0) + s) / SR;
        double acc = 0.0;  // scalar reference, serial order
        for (uint32_t i = 0; i < P; ++i) {
            const double f = parts[i * 3], a = parts[i * 3 + 1], ph = parts[i * 3 + 2];
            acc += a * std::sin(TWO_PI * f * t + ph);
        }
        return static_cast<float>(acc);
    };
    auto make_partials = [](uint32_t P) {
        std::vector<float> m(static_cast<std::size_t>(P) * 3);
        for (uint32_t i = 0; i < P; ++i) {
            m[i * 3 + 0] = 55.0f + 11.0f * static_cast<float>(i);   // freq
            m[i * 3 + 1] = 1.0f / (1.0f + static_cast<float>(i));   // amp
            m[i * 3 + 2] = 0.1f * static_cast<float>(i);            // phase
        }
        return m;
    };

    // Cooperative-routed: non-multiple-of-256 block; partial counts spanning WG.
    const uint32_t S = 333;
    for (uint32_t P : {1u, 2u, 200u, 256u, 300u, 1000u}) {
        const auto parts = make_partials(P);
        std::vector<float> out(S, 0.0f), out2(S, 0.0f);
        REQUIRE(compute->additive_synth(parts.data(), out.data(), P, S, SR, 0.0f));
        REQUIRE(compute->additive_synth(parts.data(), out2.data(), P, S, SR, 0.0f));
        for (uint32_t s = 0; s < S; ++s) {
            const float ref = cpu_add(parts, P, s, 0.0f);
            REQUIRE(std::abs(out[s] - ref) < 1e-3f * (1.0f + std::abs(ref)));
            REQUIRE(out[s] == out2[s]);  // deterministic run-to-run
        }
    }

    // Serial-routed: a block large enough to fill the device on the serial kernel
    // (ceil(S/256) >= 32) routes to the unchanged one-thread-per-sample path.
    {
        const uint32_t S2 = 16384, P = 300;  // ceil(16384/256)=64 >= 32 -> serial
        const auto parts = make_partials(P);
        std::vector<float> out(S2, 0.0f), out2(S2, 0.0f);
        REQUIRE(compute->additive_synth(parts.data(), out.data(), P, S2, SR, 0.0f));
        REQUIRE(compute->additive_synth(parts.data(), out2.data(), P, S2, SR, 0.0f));
        for (uint32_t s = 0; s < S2; ++s) {
            const float ref = cpu_add(parts, P, s, 0.0f);
            REQUIRE(std::abs(out[s] - ref) < 1e-3f * (1.0f + std::abs(ref)));
            REQUIRE(out[s] == out2[s]);
        }
    }
}

TEST_CASE("GpuCompute additive synth grid-strides past the workgroup cap",
          "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);
    if (const auto why = software_adapter(*compute); !why.empty())
        SKIP(why);

    constexpr float SR = 48000.0f;
    constexpr double TWO_PI = 6.28318530717958647692;
    auto cpu_add = [&](const std::vector<float>& parts, uint32_t P, uint32_t s, float t0) {
        const double t = (static_cast<double>(t0) + s) / SR;
        double acc = 0.0;
        for (uint32_t i = 0; i < P; ++i) {
            const double f = parts[i * 3], a = parts[i * 3 + 1], ph = parts[i * 3 + 2];
            acc += a * std::sin(TWO_PI * f * t + ph);
        }
        return static_cast<float>(acc);
    };
    const std::vector<float> parts = {55.0f, 1.0f, 0.0f}; // one partial

    // Grid-stride path (cooperative): a block whose serial dispatch would exceed
    // the 65535 workgroup-per-dimension cap routes to the cooperative kernel,
    // which caps its dispatch and grid-strides — so each workgroup wraps to
    // several samples. Only reachable at the maximum supported block, so keep the
    // per-sample work tiny (P=1) and spot-check indices across the wrap boundary.
    {
        const uint32_t Sbig = 1u << 24;  // 16,777,216 -> ceil/256 = 65536 > 65535
        const uint32_t P = 1;
        std::vector<float> out(Sbig, 0.0f);
        REQUIRE(compute->additive_synth(parts.data(), out.data(), P, Sbig, SR, 0.0f));
        // Check indices at LOW t only: at very large sample indices t is huge and
        // f32 sin's argument-reduction error swamps the double-precision reference
        // (an f32-large-angle artifact shared with the serial kernel, not a
        // grid-stride bug). Workgroup 0 owns samples {0, 65535, 131070} (dispatch
        // caps at 65535, so stride == 65535), so these still exercise the wrap.
        for (uint32_t s : {0u, 1u, 65535u, 65536u, 131070u, 131071u}) {
            const float ref = cpu_add(parts, P, s, 0.0f);
            REQUIRE(std::abs(out[s] - ref) < 1e-3f * (1.0f + std::abs(ref)));
        }
    }
}

TEST_CASE("GpuCompute modal strike decays and carries mode frequencies",
          "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t N = 8192;
    constexpr float SR = 48000.0f;
    const float fA = 300.0f, fB = 1200.0f;
    // [freq, amp, decay, phase]; fB decays much faster than fA. Decay rates
    // chosen so the strike clearly decays >2x across the ~0.17 s buffer.
    std::vector<float> modes = {fA, 1.0f, 12.0f, 0.0f, fB, 1.0f, 40.0f, 0.0f};
    std::vector<float> out(N, 0.0f);
    REQUIRE(compute->modal_strike(modes.data(), out.data(), 2, N, SR, 0.0f));

    auto rms = [&](uint32_t a, uint32_t b) {
        double e = 0.0; for (uint32_t i = a; i < b; ++i) e += out[i] * out[i];
        return std::sqrt(e / (b - a));
    };
    const float early = rms(0, 1024), late = rms(N - 1024, N);
    REQUIRE(early > 0.01f);
    REQUIRE(early > late * 2.0f);  // the strike decays

    std::vector<std::complex<float>> s(N);
    for (uint32_t i = 0; i < N; ++i) s[i] = std::complex<float>(out[i], 0.0f);
    pulp::signal::Fft fft(static_cast<int>(N));
    fft.forward(s.data());
    auto band = [&](uint32_t c) {
        float m = 0.0f;
        for (int k = static_cast<int>(c) - 3; k <= static_cast<int>(c) + 3; ++k)
            m = std::max(m, std::abs(s[static_cast<uint32_t>(k)]));
        return m;
    };
    const uint32_t binA = static_cast<uint32_t>(fA * N / SR + 0.5f);
    const uint32_t binB = static_cast<uint32_t>(fB * N / SR + 0.5f);
    REQUIRE(band(binA) > 5.0f * band(binA + 60));   // clear resonance at fA
    REQUIRE(band(binB) > band(binB + 60));          // energy at fB too

    REQUIRE_FALSE(compute->modal_strike(modes.data(), out.data(), 0, N, SR, 0.0f));
}

// Guards the block-parallel modal_strike reshape (one workgroup per sample, WG
// lanes tree-reducing the modes sum): numeric parity with a scalar CPU reference
// across mode counts that span below / at / above the 256-lane workgroup, a
// sample count that is NOT a multiple of the workgroup, and run-to-run
// determinism (the tree reduction is fixed-order and atomics-free).
TEST_CASE("GpuCompute modal strike matches a CPU reference across workgroup sizes",
          "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr float SR = 48000.0f;
    constexpr double TWO_PI = 6.28318530717958647692;
    auto cpu_modal = [&](const std::vector<float>& modes, uint32_t M, uint32_t s,
                         float t0) {
        const double t = (static_cast<double>(t0) + s) / SR;
        double acc = 0.0;  // scalar reference, serial order
        for (uint32_t i = 0; i < M; ++i) {
            const double f = modes[i * 4], a = modes[i * 4 + 1],
                         d = modes[i * 4 + 2], ph = modes[i * 4 + 3];
            acc += a * std::exp(-d * t) * std::sin(TWO_PI * f * t + ph);
        }
        return static_cast<float>(acc);
    };
    auto make_modes = [](uint32_t M) {
        std::vector<float> m(static_cast<std::size_t>(M) * 4);
        for (uint32_t i = 0; i < M; ++i) {
            m[i * 4 + 0] = 100.0f + 7.0f * static_cast<float>(i);   // freq
            m[i * 4 + 1] = 1.0f / (1.0f + static_cast<float>(i));   // amp (decaying)
            m[i * 4 + 2] = 3.0f + 0.05f * static_cast<float>(i);    // decay
            m[i * 4 + 3] = 0.1f * static_cast<float>(i);            // phase
        }
        return m;
    };

    // Non-multiple-of-256 sample count; mode counts spanning the workgroup width.
    const uint32_t S = 333;
    for (uint32_t M : {1u, 2u, 200u, 256u, 300u, 1000u}) {
        const auto modes = make_modes(M);
        std::vector<float> out(S, 0.0f), out2(S, 0.0f);
        REQUIRE(compute->modal_strike(modes.data(), out.data(), M, S, SR, 0.0f));
        REQUIRE(compute->modal_strike(modes.data(), out2.data(), M, S, SR, 0.0f));
        for (uint32_t s = 0; s < S; ++s) {
            const float ref = cpu_modal(modes, M, s, 0.0f);
            REQUIRE(std::abs(out[s] - ref) < 1e-3f * (1.0f + std::abs(ref)));
            REQUIRE(out[s] == out2[s]);  // deterministic run-to-run
        }
    }

    // Serial-routed path: a big sample block with few modes routes to the serial
    // one-thread-per-sample kernel (ceil(S/256) >= 8, num_modes < 512). Verify
    // that route stays correct + deterministic too.
    {
        const uint32_t S2 = 4096, M = 64;
        const auto modes = make_modes(M);
        std::vector<float> out(S2, 0.0f), out2(S2, 0.0f);
        REQUIRE(compute->modal_strike(modes.data(), out.data(), M, S2, SR, 0.0f));
        REQUIRE(compute->modal_strike(modes.data(), out2.data(), M, S2, SR, 0.0f));
        for (uint32_t s = 0; s < S2; ++s) {
            const float ref = cpu_modal(modes, M, s, 0.0f);
            REQUIRE(std::abs(out[s] - ref) < 1e-3f * (1.0f + std::abs(ref)));
            REQUIRE(out[s] == out2[s]);
        }
    }
}

TEST_CASE("GpuCompute modal strike grid-strides past the workgroup cap", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);
    if (const auto why = software_adapter(*compute); !why.empty())
        SKIP(why);

    constexpr float SR = 48000.0f;
    constexpr double TWO_PI = 6.28318530717958647692;
    auto cpu_modal = [&](const std::vector<float>& modes, uint32_t M, uint32_t s, float t0) {
        const double t = (static_cast<double>(t0) + s) / SR;
        double acc = 0.0;
        for (uint32_t i = 0; i < M; ++i) {
            const double f = modes[i * 4], a = modes[i * 4 + 1], d = modes[i * 4 + 2],
                         ph = modes[i * 4 + 3];
            acc += a * std::exp(-d * t) * std::sin(TWO_PI * f * t + ph);
        }
        return static_cast<float>(acc);
    };
    auto make_modes = [](uint32_t M) {
        std::vector<float> m(static_cast<std::size_t>(M) * 4);
        for (uint32_t i = 0; i < M; ++i) {
            m[i * 4 + 0] = 100.0f + 7.0f * static_cast<float>(i);
            m[i * 4 + 1] = 1.0f / (1.0f + static_cast<float>(i));
            m[i * 4 + 2] = 3.0f + 0.05f * static_cast<float>(i);
            m[i * 4 + 3] = 0.1f * static_cast<float>(i);
        }
        return m;
    };

    // Grid-stride path in the cooperative kernel: more samples than the 65535
    // workgroup-per-dimension cap, so each workgroup wraps to several samples.
    // num_modes >= 512 forces the cooperative route. Spot-check a spread of
    // indices (including across the 65535 boundary).
    {
        const uint32_t Sbig = 70000, M = 512;
        const auto modes = make_modes(M);
        std::vector<float> out(Sbig, 0.0f);
        REQUIRE(compute->modal_strike(modes.data(), out.data(), M, Sbig, SR, 0.0f));
        for (uint32_t s : {0u, 1u, 65534u, 65535u, 65536u, 69999u}) {
            const float ref = cpu_modal(modes, M, s, 0.0f);
            REQUIRE(std::abs(out[s] - ref) < 1e-3f * (1.0f + std::abs(ref)));
        }
    }
}

TEST_CASE("GpuCompute granular cloud places windowed grains", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t SRCLEN = 4096, N = 2048;
    std::vector<float> source(SRCLEN);
    for (uint32_t i = 0; i < SRCLEN; ++i) source[i] = std::sin(0.1f * i);

    // Two grains: [onset, duration, src_pos, pitch, amp].
    std::vector<float> grains = {
        100.0f, 256.0f, 0.0f,   1.0f, 1.0f,
        1000.0f, 256.0f, 500.0f, 1.0f, 1.0f,
    };
    std::vector<float> out(N, 0.0f);
    REQUIRE(compute->granular_cloud(grains.data(), source.data(), out.data(), 2, SRCLEN, N));

    auto rms = [&](uint32_t a, uint32_t b) {
        double e = 0.0; for (uint32_t i = a; i < b; ++i) e += out[i] * out[i];
        return std::sqrt(e / (b - a));
    };
    REQUIRE(rms(0, 90) < 1e-4f);          // silence before grain 1
    REQUIRE(rms(150, 350) > 0.05f);        // energy inside grain 1
    REQUIRE(rms(400, 950) < 1e-4f);        // silent gap between grains
    REQUIRE(rms(1050, 1250) > 0.05f);      // energy inside grain 2
    REQUIRE(rms(1300, N) < 1e-4f);         // silence after grain 2

    // Hann window: grain center louder than its edge.
    REQUIRE(rms(220, 240) > rms(102, 112));

    REQUIRE_FALSE(compute->granular_cloud(grains.data(), source.data(), out.data(), 0, SRCLEN, N));
}

TEST_CASE("GpuCompute dense_tanh matches CPU", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t IN = 5, OUT = 4;
    std::vector<float> x(IN), w(OUT * IN), b(OUT), out(OUT, 0.0f), ref(OUT, 0.0f);
    for (uint32_t i = 0; i < IN; ++i) x[i] = std::sin(0.4f * i) - 0.2f;
    for (uint32_t i = 0; i < OUT * IN; ++i) w[i] = std::cos(0.15f * i) * 0.5f;
    for (uint32_t j = 0; j < OUT; ++j) b[j] = 0.1f * j - 0.15f;

    REQUIRE(compute->dense_tanh(x.data(), w.data(), b.data(), out.data(), IN, OUT));

    for (uint32_t j = 0; j < OUT; ++j) {
        double acc = b[j];
        for (uint32_t i = 0; i < IN; ++i) acc += static_cast<double>(w[j * IN + i]) * x[i];
        ref[j] = std::tanh(static_cast<float>(acc));
    }
    for (uint32_t j = 0; j < OUT; ++j)
        REQUIRE(std::abs(out[j] - ref[j]) < 1e-4f);

    REQUIRE_FALSE(compute->dense_tanh(x.data(), w.data(), b.data(), out.data(), 0, OUT));
}

TEST_CASE("GpuCompute dense_tanh saturates large pre-activations to exactly +-1",
          "[render][gpu][compute]") {
    // Some backends' tanh returns NaN once |x| is large; the kernel must
    // saturate instead, exactly as float std::tanh does.
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t IN = 1, OUT = 6;
    const std::vector<float> x = {1.0f};
    const std::vector<float> w = {20.0f, -20.0f, 90.0f, -90.0f, 1.0e6f, -1.0e6f};
    const std::vector<float> b(OUT, 0.0f);
    std::vector<float> out(OUT, 0.0f);
    REQUIRE(compute->dense_tanh(x.data(), w.data(), b.data(), out.data(), IN, OUT));
    for (uint32_t j = 0; j < OUT; ++j) {
        INFO("pre-activation " << w[j]);
        REQUIRE(std::isfinite(out[j]));
        REQUIRE(out[j] == (w[j] > 0.0f ? 1.0f : -1.0f));
    }
}

// ── Fused WaveNet inference ─────────────────────────────────────────────────

namespace {
// Scalar CPU reference for the simplest WaveNet: 1 array, 1 layer, channels=1,
// kernel=1, ungated, no head bias. With kernel=1 there is no dilation history so
// each output sample depends only on the current input:
//   layer_in = Wre * x
//   z        = Wconv * layer_in + bconv + Wmix * x   (condition = the raw input)
//   a        = tanh(z)                               (the head accumulates a)
//   out      = Whr * a * head_scale
// The layer1x1 (residual) weights exist in the blob but do not affect a
// single-layer array's output (nothing downstream consumes the residual).
float wavenet_ref_1x1(float x, float Wre, float Wconv, float bconv, float Wmix,
                      float Whr, float head_scale) {
    const float layer_in = Wre * x;
    const float z = Wconv * layer_in + bconv + Wmix * x;
    return Whr * std::tanh(z) * head_scale;
}

// Two chained arrays (each channels=1/kernel=1/1 layer/ungated/head_size=1). The
// point of coverage: array 1's head accumulator is SEEDED with array 0's head
// output before it accumulates its own activation, and array 0's accumulator
// starts cleared. If the seed were dropped (or array 0 not cleared) the result
// changes grossly — so this pins the submission-diet's "clear array 0 only, seed
// the rest" contract. rechannel of array 1 reads array 0's residual output; the
// input mixin uses the original mono input for every array.
float wavenet_ref_1x1_2arrays(float x,
                              float Wre0, float Wconv0, float bconv0, float Wmix0,
                              float W1x1_0, float b1x1_0, float Whr0,
                              float Wre1, float Wconv1, float bconv1, float Wmix1,
                              float Whr1, float head_scale) {
    const float lin0 = Wre0 * x;
    const float z0 = Wconv0 * lin0 + bconv0 + Wmix0 * x;
    const float a0 = std::tanh(z0);
    const float head0 = Whr0 * a0;                       // array 0 head output = the seed
    const float res0 = lin0 + b1x1_0 + W1x1_0 * a0;      // residual → array 1 rechannel input
    const float lin1 = Wre1 * res0;
    const float z1 = Wconv1 * lin1 + bconv1 + Wmix1 * x;
    const float headacc1 = head0 + std::tanh(z1);        // SEED + array 1 activation
    return head_scale * (Whr1 * headacc1);
}

// General scalar reference for a SINGLE WaveNet array (arbitrary channels C,
// kernel K, layer count L, per-layer dilations, gated/ungated, head_size H,
// head_bias) computed the way the block-parallel GPU shader computes it: as a
// block convolution over the B-sample block with zero history before t=0. It
// walks the flat weight blob with prepare_wavenet's exact offsets (rechannel →
// per-layer [convW, convB, mixW, l1W, l1B] → head rechannel), reproduces the
// dilated conv + input-mixin, the gated/ungated activation, the cross-layer head
// accumulate, and the residual 1x1, then the head rechannel and head_scale. The
// scale pass reads channel 0 of each sample's head vector, so out[t] =
// head_scale * headout[t][0]. Accumulates in double to serve as the golden value
// the float32 GPU result is checked against. This is the coverage the audit of
// #5878 found missing: every prior WaveNet test runs C<=4, so nothing exercised
// the 33<=C<=64 regime where a lane owns multiple channels via the shader's
// `oc += WG` stride loop (Z = 2C > WG = 64 lanes when gated).
std::vector<double> wavenet_ref_single_array(
    const std::vector<float>& w, uint32_t C, uint32_t K, uint32_t L,
    const std::vector<uint32_t>& dils, uint32_t H, bool gated, bool head_bias,
    float head_scale, const std::vector<float>& in) {
    const uint32_t B = static_cast<uint32_t>(in.size());
    const uint32_t Z = gated ? 2u * C : C;
    auto W = [&](std::size_t i) { return static_cast<double>(w[i]); };

    // Walk the blob to resolve offsets, exactly as prepare_wavenet does.
    std::size_t off = 0;
    const std::size_t rc_w = off; off += static_cast<std::size_t>(C) * 1u;  // rechannel (input_size==1)
    struct Ly { std::size_t conv_w, conv_b, mix_w, l1_w, l1_b; uint32_t dil; };
    std::vector<Ly> layers;
    uint32_t max_dil = 1;
    for (uint32_t l = 0; l < L; ++l) max_dil = dils[l] > max_dil ? dils[l] : max_dil;
    for (uint32_t l = 0; l < L; ++l) {
        Ly ly{};
        ly.conv_w = off; off += static_cast<std::size_t>(Z) * C * K;
        ly.conv_b = off; off += Z;
        ly.mix_w = off; off += Z;                          // condition_size == 1
        ly.l1_w = off; off += static_cast<std::size_t>(C) * C;
        ly.l1_b = off; off += C;
        ly.dil = dils[l];
        layers.push_back(ly);
    }
    const std::size_t hr_w = off; off += static_cast<std::size_t>(H) * C;
    const std::size_t hr_b = off; // valid only when head_bias

    const uint32_t PAD = max_dil * (K - 1u);
    const std::size_t cols = static_cast<std::size_t>(PAD) + B;

    // act[0]: rechannel of the mono input. History columns [0,PAD) stay zero.
    std::vector<std::vector<double>> cur(cols, std::vector<double>(C, 0.0));
    for (uint32_t t = 0; t < B; ++t)
        for (uint32_t oc = 0; oc < C; ++oc)
            cur[PAD + t][oc] = W(rc_w + oc) * static_cast<double>(in[t]);

    std::vector<std::vector<double>> hacc(B, std::vector<double>(C, 0.0));
    for (const auto& ly : layers) {
        std::vector<std::vector<double>> nxt(cols, std::vector<double>(C, 0.0));
        for (uint32_t t = 0; t < B; ++t) {
            const std::size_t acol = PAD + t;
            std::vector<double> z(Z, 0.0);
            for (uint32_t oc = 0; oc < Z; ++oc) {
                double acc = W(ly.conv_b + oc);
                for (uint32_t k = 0; k < K; ++k) {
                    const uint32_t back = ly.dil * (K - 1u - k);   // pad >= max back
                    const std::size_t col = acol - back;
                    const std::size_t wbase = ly.conv_w + static_cast<std::size_t>(oc) * C * K + k;
                    for (uint32_t ic = 0; ic < C; ++ic)
                        acc += W(wbase + static_cast<std::size_t>(ic) * K) * cur[col][ic];
                }
                acc += W(ly.mix_w + oc) * static_cast<double>(in[t]);  // input_mixin
                z[oc] = acc;
            }
            std::vector<double> a(C, 0.0);
            for (uint32_t c = 0; c < C; ++c)
                a[c] = gated ? std::tanh(z[c]) * (1.0 / (1.0 + std::exp(-z[C + c])))
                             : std::tanh(z[c]);
            for (uint32_t c = 0; c < C; ++c) hacc[t][c] += a[c];  // head accumulate
            for (uint32_t oc = 0; oc < C; ++oc) {                 // residual 1x1
                double r = W(ly.l1_b + oc);
                for (uint32_t ic = 0; ic < C; ++ic)
                    r += W(ly.l1_w + static_cast<std::size_t>(oc) * C + ic) * a[ic];
                nxt[acol][oc] = cur[acol][oc] + r;
            }
        }
        cur = std::move(nxt);
    }

    std::vector<double> out(B, 0.0);
    for (uint32_t t = 0; t < B; ++t) {
        double acc = head_bias ? W(hr_b + 0) : 0.0;   // head rechannel, channel 0 only
        for (uint32_t ic = 0; ic < C; ++ic)
            acc += W(hr_w + 0 * C + ic) * hacc[t][ic];
        out[t] = static_cast<double>(head_scale) * acc;
    }
    return out;
}
}  // namespace

TEST_CASE("GpuCompute wavenet_forward matches a scalar reference",
          "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    // Weight blob for 1 array / 1 layer / channels=1 / kernel=1 / ungated:
    // [rechannel Wre][conv Wconv][conv bconv][mixin Wmix]
    // [layer1x1 W1x1][layer1x1 b1x1][head_rechannel Whr][trailing head_scale].
    const float Wre = 0.7f, Wconv = 1.3f, bconv = -0.2f, Wmix = 0.5f;
    const float W1x1 = 0.9f, b1x1 = 0.1f, Whr = 1.1f, head_scale = 0.8f;
    std::vector<float> weights = {Wre, Wconv, bconv, Wmix, W1x1, b1x1, Whr, head_scale};

    std::vector<uint32_t> dilations = {1};
    GpuCompute::WavenetLayerArraySpec spec;
    spec.input_size = 1; spec.condition_size = 1; spec.channels = 1;
    spec.kernel = 1; spec.head_size = 1; spec.gated = 0; spec.head_bias = 0;
    spec.dilations = dilations.data(); spec.num_layers = 1;

    const uint32_t B = 16;
    REQUIRE(compute->prepare_wavenet(&spec, 1, weights.data(),
                                     static_cast<uint32_t>(weights.size()), B, head_scale));

    std::vector<float> in(B), out(B, 0.0f);
    for (uint32_t i = 0; i < B; ++i) in[i] = 0.3f * std::sin(0.2f * i) - 0.1f;
    REQUIRE(compute->wavenet_forward(in.data(), out.data(), B));

    for (uint32_t i = 0; i < B; ++i) {
        const float expect =
            wavenet_ref_1x1(in[i], Wre, Wconv, bconv, Wmix, Whr, head_scale);
        REQUIRE(std::abs(out[i] - expect) < 1e-5f);
    }
}

TEST_CASE("GpuCompute wavenet_forward is deterministic across a gated multi-layer net",
          "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    // 1 array, 2 gated dilated layers, channels=4, kernel=3, head_size=4. This
    // exercises the gated (tanh*sigmoid) path, multi-channel conv, dilation
    // history, and the head accumulate/rechannel — not a hand reference, but a
    // determinism + finiteness contract on the full forward.
    const uint32_t C = 4, K = 3, L = 2, H = 4, Z = 2 * C;
    const uint32_t need = C /*rechannel*/
        + L * (Z * C * K + Z /*conv W+b*/ + Z /*mixin*/ + C * C + C /*1x1 W+b*/)
        + H * C /*head rechannel*/ + 1 /*trailing head_scale*/;
    std::vector<float> weights(need);
    for (uint32_t i = 0; i < need; ++i)
        weights[i] = 0.15f * std::sin(0.37f * i) - 0.05f * std::cos(0.11f * i);

    std::vector<uint32_t> dilations = {1, 2};
    GpuCompute::WavenetLayerArraySpec spec;
    spec.input_size = 1; spec.condition_size = 1; spec.channels = C;
    spec.kernel = K; spec.head_size = H; spec.gated = 1; spec.head_bias = 0;
    spec.dilations = dilations.data(); spec.num_layers = L;

    const uint32_t B = 32;
    const float head_scale = 0.6f;
    std::vector<float> in(B);
    for (uint32_t i = 0; i < B; ++i) in[i] = 0.4f * std::sin(0.23f * i);

    std::vector<float> a(B, 0.0f), b(B, 0.0f);
    REQUIRE(compute->prepare_wavenet(&spec, 1, weights.data(), need, B, head_scale));
    REQUIRE(compute->wavenet_forward(in.data(), a.data(), B));
    // A fresh plan on the same input must reproduce it bit-for-bit.
    REQUIRE(compute->prepare_wavenet(&spec, 1, weights.data(), need, B, head_scale));
    REQUIRE(compute->wavenet_forward(in.data(), b.data(), B));
    for (uint32_t i = 0; i < B; ++i) {
        REQUIRE(std::isfinite(a[i]));
        REQUIRE(a[i] == b[i]);
    }
}

TEST_CASE("GpuCompute wavenet_forward chains two arrays through the head seed",
          "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    // Two arrays, each channels=1/kernel=1/1 layer/ungated/head_size=1. This is
    // the multi-array topology real .nam WaveNets use, and the one the submission
    // diet optimizes: only array 0's head accumulator is cleared, and array 1's
    // is seeded from array 0's head output. Weight blob is [array0 7][array1 7]
    // [trailing head_scale] = 15 floats, laid out as prepare_wavenet consumes it.
    const float Wre0 = 0.7f, Wconv0 = 1.3f, bconv0 = -0.2f, Wmix0 = 0.5f;
    const float W1x1_0 = 0.9f, b1x1_0 = 0.1f, Whr0 = 1.1f;
    const float Wre1 = 0.6f, Wconv1 = -0.8f, bconv1 = 0.15f, Wmix1 = 0.4f;
    const float W1x1_1 = 0.5f, b1x1_1 = -0.05f, Whr1 = 0.95f;
    const float head_scale = 0.8f;
    std::vector<float> weights = {
        Wre0, Wconv0, bconv0, Wmix0, W1x1_0, b1x1_0, Whr0,
        Wre1, Wconv1, bconv1, Wmix1, W1x1_1, b1x1_1, Whr1,
        head_scale};

    std::vector<uint32_t> dilations = {1};
    GpuCompute::WavenetLayerArraySpec spec;
    spec.input_size = 1; spec.condition_size = 1; spec.channels = 1;
    spec.kernel = 1; spec.head_size = 1; spec.gated = 0; spec.head_bias = 0;
    spec.dilations = dilations.data(); spec.num_layers = 1;
    GpuCompute::WavenetLayerArraySpec specs[2] = {spec, spec};

    const uint32_t B = 16;
    REQUIRE(compute->prepare_wavenet(specs, 2, weights.data(),
                                     static_cast<uint32_t>(weights.size()), B, head_scale));

    std::vector<float> in(B), out(B, 0.0f);
    for (uint32_t i = 0; i < B; ++i) in[i] = 0.3f * std::sin(0.2f * i) - 0.1f;
    REQUIRE(compute->wavenet_forward(in.data(), out.data(), B));

    for (uint32_t i = 0; i < B; ++i) {
        const float expect = wavenet_ref_1x1_2arrays(
            in[i], Wre0, Wconv0, bconv0, Wmix0, W1x1_0, b1x1_0, Whr0,
            Wre1, Wconv1, bconv1, Wmix1, Whr1, head_scale);
        REQUIRE(std::abs(out[i] - expect) < 5e-5f);
    }
}

TEST_CASE("GpuCompute wavenet_forward keeps two instances independent on one device",
          "[render][gpu][compute]") {
    // Two WaveNet streams (e.g. stereo channels) prepared on ONE device with the
    // SAME block_size but different weights must not collide: each instance keeps
    // its own device buffers and produces its own reference. Before the plans were
    // keyed by (block_size, instance) the second prepare clobbered the shared plan,
    // so instance 0 would have run instance 1's weights — this pins the isolation
    // that lets a stereo plugin share one device instead of one per channel.
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    std::vector<uint32_t> dilations = {1};
    GpuCompute::WavenetLayerArraySpec spec;
    spec.input_size = 1; spec.condition_size = 1; spec.channels = 1;
    spec.kernel = 1; spec.head_size = 1; spec.gated = 0; spec.head_bias = 0;
    spec.dilations = dilations.data(); spec.num_layers = 1;

    // Distinct weights per instance so a collision would be caught by value.
    const float head_scale0 = 0.8f, head_scale1 = 0.6f;
    std::vector<float> w0 = {0.7f, 1.3f, -0.2f, 0.5f, 0.9f, 0.1f, 1.1f, head_scale0};
    std::vector<float> w1 = {0.4f, 0.9f,  0.3f, 1.2f, 0.6f, 0.2f, 0.7f, head_scale1};

    const uint32_t B = 16;
    // Prepare BOTH instances before forwarding EITHER — the ordering under which a
    // shared-plan bug would let instance 1's prepare overwrite instance 0.
    REQUIRE(compute->prepare_wavenet(&spec, 1, w0.data(),
                                     static_cast<uint32_t>(w0.size()), B, head_scale0, 0));
    REQUIRE(compute->prepare_wavenet(&spec, 1, w1.data(),
                                     static_cast<uint32_t>(w1.size()), B, head_scale1, 1));

    std::vector<float> in0(B), in1(B), out0(B, 0.0f), out1(B, 0.0f);
    for (uint32_t i = 0; i < B; ++i) {
        in0[i] = 0.3f * std::sin(0.2f * i) - 0.1f;
        in1[i] = 0.25f * std::cos(0.17f * i) + 0.05f;
    }
    REQUIRE(compute->wavenet_forward(in0.data(), out0.data(), B, 0));
    REQUIRE(compute->wavenet_forward(in1.data(), out1.data(), B, 1));

    for (uint32_t i = 0; i < B; ++i) {
        const float e0 = wavenet_ref_1x1(in0[i], w0[0], w0[1], w0[2], w0[3], w0[6], head_scale0);
        const float e1 = wavenet_ref_1x1(in1[i], w1[0], w1[1], w1[2], w1[3], w1[6], head_scale1);
        REQUIRE(std::abs(out0[i] - e0) < 1e-5f);
        REQUIRE(std::abs(out1[i] - e1) < 1e-5f);
    }
}

namespace {
// Deterministic small weights that keep the gated activations well away from the
// saturation tails (so the golden double reference and the float32 GPU result
// stay comparable to a tight tolerance) while still filling the whole blob.
std::vector<float> wavenet_weight_blob(uint32_t need) {
    std::vector<float> w(need);
    for (uint32_t i = 0; i < need; ++i)
        w[i] = 0.03f * std::sin(0.29f * i + 0.5f) - 0.012f * std::cos(0.017f * i);
    return w;
}
// prepare_wavenet's exact weight count for one gated/ungated single array with
// head_size H and no head bias.
uint32_t wavenet_single_array_len(uint32_t C, uint32_t K, uint32_t L, uint32_t H,
                                  bool gated) {
    const uint32_t Z = gated ? 2u * C : C;
    uint32_t need = C;  // rechannel (input_size == 1)
    need += L * (Z * C * K + Z + Z + C * C + C);
    need += H * C;      // head rechannel (no head bias)
    need += 1;          // trailing head_scale
    return need;
}
}  // namespace

TEST_CASE("GpuCompute wavenet_forward matches a scalar reference at 33<=C<=64 "
          "(multi-channel-per-lane)", "[render][gpu][compute]") {
    // The audit of #5878 confirmed the block-parallel layer shader is provably
    // correct for 33<=C<=64 — each of the WG=64 lanes then owns MULTIPLE output
    // channels through the `oc += WG` stride loop (gated => Z = 2C up to 128 > 64)
    // — but NO prior test drove that regime (every existing WaveNet test and every
    // real .nam model runs C<=32/C<=4). This closes the gap: a gated, multi-layer,
    // dilated array with C=48 (Z=96) checked bit-close against the scalar golden.
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    const uint32_t C = 48, K = 3, L = 2, H = 1;
    const bool gated = true;
    std::vector<uint32_t> dilations = {1, 2};
    const uint32_t need = wavenet_single_array_len(C, K, L, H, gated);
    std::vector<float> weights = wavenet_weight_blob(need);
    const float head_scale = 0.7f;

    GpuCompute::WavenetLayerArraySpec spec;
    spec.input_size = 1; spec.condition_size = 1; spec.channels = C;
    spec.kernel = K; spec.head_size = H; spec.gated = 1; spec.head_bias = 0;
    spec.dilations = dilations.data(); spec.num_layers = L;

    const uint32_t B = 24;
    REQUIRE(compute->prepare_wavenet(&spec, 1, weights.data(), need, B, head_scale));

    std::vector<float> in(B), out(B, 0.0f);
    for (uint32_t i = 0; i < B; ++i) in[i] = 0.35f * std::sin(0.21f * i) - 0.08f;
    REQUIRE(compute->wavenet_forward(in.data(), out.data(), B));

    const std::vector<double> expect = wavenet_ref_single_array(
        weights, C, K, L, dilations, H, gated, /*head_bias=*/false, head_scale, in);
    for (uint32_t i = 0; i < B; ++i) {
        REQUIRE(std::isfinite(out[i]));
        REQUIRE(std::abs(out[i] - expect[i]) <= 1e-3 + 1e-3 * std::abs(expect[i]));
    }
}

TEST_CASE("GpuCompute wavenet_forward matches a scalar reference with a "
          "single-sample block (B=1)", "[render][gpu][compute]") {
    // The audit also flagged B=1 as an untested dispatch regime: the layer pass
    // dispatches exactly B workgroups, so B=1 is a SINGLE workgroup (all history
    // taps read the zero-initialized pre-block columns). Combined with C=64 (the
    // channel cap, gated => Z=128 fully populating the shared zbuf), this pins both
    // the smallest block and the widest channel dimension the shader supports.
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    const uint32_t C = 64, K = 3, L = 2, H = 1;
    const bool gated = true;
    std::vector<uint32_t> dilations = {1, 2};
    const uint32_t need = wavenet_single_array_len(C, K, L, H, gated);
    std::vector<float> weights = wavenet_weight_blob(need);
    const float head_scale = 0.8f;

    GpuCompute::WavenetLayerArraySpec spec;
    spec.input_size = 1; spec.condition_size = 1; spec.channels = C;
    spec.kernel = K; spec.head_size = H; spec.gated = 1; spec.head_bias = 0;
    spec.dilations = dilations.data(); spec.num_layers = L;

    const uint32_t B = 1;
    REQUIRE(compute->prepare_wavenet(&spec, 1, weights.data(), need, B, head_scale));

    std::vector<float> in(B, 0.27f), out(B, 0.0f);
    REQUIRE(compute->wavenet_forward(in.data(), out.data(), B));

    const std::vector<double> expect = wavenet_ref_single_array(
        weights, C, K, L, dilations, H, gated, /*head_bias=*/false, head_scale, in);
    REQUIRE(std::isfinite(out[0]));
    REQUIRE(std::abs(out[0] - expect[0]) <= 1e-3 + 1e-3 * std::abs(expect[0]));
}

TEST_CASE("GpuCompute wavenet_forward stays finite when activations saturate",
          "[render][gpu][compute]") {
    // Hot captures drive the layer pre-activations far past tanh's knee. A
    // backend tanh that returns NaN there turns the whole block (and every
    // later block, through the dilation history) into NaN; the shader must
    // saturate like float std::tanh, on both the gated and ungated paths.
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    for (const bool gated : {false, true}) {
        INFO("gated " << gated);
        const uint32_t C = 8, K = 3, L = 2, H = 1;
        std::vector<uint32_t> dilations = {1, 2};
        const uint32_t need = wavenet_single_array_len(C, K, L, H, gated);
        std::vector<float> weights = wavenet_weight_blob(need);
        for (auto& v : weights)
            v *= 60.0f; // push |z| well past the point where tanh saturates
        const float head_scale = 0.5f;

        GpuCompute::WavenetLayerArraySpec spec;
        spec.input_size = 1;
        spec.condition_size = 1;
        spec.channels = C;
        spec.kernel = K;
        spec.head_size = H;
        spec.gated = gated ? 1 : 0;
        spec.head_bias = 0;
        spec.dilations = dilations.data();
        spec.num_layers = L;

        const uint32_t B = 32;
        REQUIRE(compute->prepare_wavenet(&spec, 1, weights.data(), need, B, head_scale));

        std::vector<float> in(B), out(B, 0.0f);
        for (uint32_t i = 0; i < B; ++i)
            in[i] = std::sin(0.37f * i);
        REQUIRE(compute->wavenet_forward(in.data(), out.data(), B));

        const std::vector<double> expect = wavenet_ref_single_array(
            weights, C, K, L, dilations, H, gated, /*head_bias=*/false, head_scale, in);
        for (uint32_t i = 0; i < B; ++i) {
            INFO("sample " << i);
            REQUIRE(std::isfinite(out[i]));
            REQUIRE(std::abs(out[i] - expect[i]) <= 1e-3 + 1e-3 * std::abs(expect[i]));
        }
    }
}

TEST_CASE("GpuCompute prepare_wavenet rejects unsupported shapes",
          "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    std::vector<uint32_t> dilations = {1};
    auto base = [&]() {
        GpuCompute::WavenetLayerArraySpec s;
        s.input_size = 1; s.condition_size = 1; s.channels = 1; s.kernel = 1;
        s.head_size = 1; s.gated = 0; s.head_bias = 0;
        s.dilations = dilations.data(); s.num_layers = 1;
        return s;
    };
    // A valid 8-weight blob for the base (channels=1/kernel=1/1 layer) shape.
    std::vector<float> ok = {0.7f, 1.3f, -0.2f, 0.5f, 0.9f, 0.1f, 1.1f, 0.8f};
    const uint32_t B = 8;

    // Sanity: the base shape is accepted.
    { auto s = base(); REQUIRE(compute->prepare_wavenet(&s, 1, ok.data(), 8, B, 0.8f)); }

    // A non-mono condition is not modeled.
    { auto s = base(); s.condition_size = 2;
      REQUIRE_FALSE(compute->prepare_wavenet(&s, 1, ok.data(), 8, B, 0.8f)); }

    // Channel count above the fixed cap.
    { auto s = base(); s.channels = 65;
      REQUIRE_FALSE(compute->prepare_wavenet(&s, 1, ok.data(), 8, B, 0.8f)); }

    // Zero layers.
    { auto s = base(); s.num_layers = 0;
      REQUIRE_FALSE(compute->prepare_wavenet(&s, 1, ok.data(), 8, B, 0.8f)); }

    // A weight blob that does not match the declared shape.
    { auto s = base(); REQUIRE_FALSE(compute->prepare_wavenet(&s, 1, ok.data(), 7, B, 0.8f)); }

    // wavenet_forward before a matching prepare (wrong block size) fails.
    { auto s = base(); REQUIRE(compute->prepare_wavenet(&s, 1, ok.data(), 8, B, 0.8f));
      std::vector<float> in(B, 0.1f), out(B * 2, 0.0f);
      REQUIRE_FALSE(compute->wavenet_forward(in.data(), out.data(), B * 2)); }
}

namespace {
// A two-array dilated net shaped like a small amp capture (both arrays dilated so
// streaming history crosses block boundaries), with per-instance weights.
struct BatchNet {
    std::vector<uint32_t> d0 = {1, 2, 4, 8};
    std::vector<uint32_t> d1 = {16, 1, 2};
    GpuCompute::WavenetLayerArraySpec specs[2];
    uint32_t need = 0;
    explicit BatchNet(bool gated = false) {
        const uint32_t g = gated ? 1u : 0u;
        specs[0] = {1, 1, 4, 3, 2, g, 0, d0.data(), 4};
        specs[1] = {4, 1, 2, 3, 1, g, 1, d1.data(), 3};
        auto arr = [g](uint32_t in, uint32_t C, uint32_t K, uint32_t L, uint32_t H, bool hb) {
            const uint32_t Z = g ? 2u * C : C;
            return C * in + L * (Z * C * K + Z + Z + C * C + C) + H * C + (hb ? H : 0u);
        };
        need = arr(1, 4, 3, 4, 2, false) + arr(4, 2, 3, 3, 1, true) + 1;
    }
    std::vector<float> weights(uint32_t seed) const {
        std::vector<float> w(need);
        for (uint32_t i = 0; i < need; ++i)
            w[i] = 0.35f * std::sin(0.61f * i + 1.7f * seed) +
                   0.05f * std::cos(0.13f * i * (seed + 1));
        w.back() = 0.5f + 0.1f * seed;
        return w;
    }
};
} // namespace

TEST_CASE("GpuCompute wavenet_forward streams many blocks continuously against a reference",
          "[render][gpu][compute]") {
    // Streaming continuity across block boundaries: a block size that is not a
    // power of two, dilations reaching several blocks back, and enough blocks
    // that every layer's history storage wraps more than once. The whole stream
    // is checked against the reference run over the concatenated input in one go.
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    for (const bool gated : {false, true}) {
        INFO("gated " << gated);
        const uint32_t C = 4, K = 3, L = 4, H = 1, B = 37, blocks = 24;
        std::vector<uint32_t> dilations = {1, 8, 64, 3};
        const uint32_t need = wavenet_single_array_len(C, K, L, H, gated);
        std::vector<float> weights = wavenet_weight_blob(need);
        for (auto& v : weights)
            v *= 12.0f; // audible coupling through every layer
        const float head_scale = 0.7f;

        GpuCompute::WavenetLayerArraySpec spec;
        spec.input_size = 1;
        spec.condition_size = 1;
        spec.channels = C;
        spec.kernel = K;
        spec.head_size = H;
        spec.gated = gated ? 1 : 0;
        spec.head_bias = 0;
        spec.dilations = dilations.data();
        spec.num_layers = L;
        REQUIRE(compute->prepare_wavenet(&spec, 1, weights.data(), need, B, head_scale));

        std::vector<float> stream(static_cast<std::size_t>(B) * blocks), got(stream.size());
        for (std::size_t i = 0; i < stream.size(); ++i)
            stream[i] =
                0.8f * std::sin(0.013f * i) * std::cos(0.0031f * i) + 0.1f * std::sin(1.7f * i);
        for (uint32_t b = 0; b < blocks; ++b)
            REQUIRE(compute->wavenet_forward(stream.data() + b * B, got.data() + b * B, B));

        const std::vector<double> expect = wavenet_ref_single_array(
            weights, C, K, L, dilations, H, gated, /*head_bias=*/false, head_scale, stream);
        double peak = 0.0;
        for (std::size_t i = 0; i < stream.size(); ++i) {
            INFO("sample " << i << " (block " << i / B << ")");
            REQUIRE(std::isfinite(got[i]));
            REQUIRE(std::abs(got[i] - expect[i]) <= 1e-4 + 1e-4 * std::abs(expect[i]));
            peak = std::max(peak, std::abs(expect[i]));
        }
        REQUIRE(peak > 1e-2);
    }
}

TEST_CASE("GpuCompute prepare_wavenet bounds each layer's causal reach before allocating",
          "[render][gpu][compute]") {
    // Each layer's history is a power-of-two ring of at least
    // dilation*(kernel-1) + block columns. Untrusted model files can carry any
    // dilation, so preparation must refuse a reach past 2^20 samples at once,
    // including reaches that wrap 32-bit arithmetic, instead of sizing (or
    // never finishing sizing) the ring.
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    const auto prepare = [&](uint32_t kernel, uint32_t dilation, uint32_t block) {
        std::vector<uint32_t> dilations = {dilation};
        GpuCompute::WavenetLayerArraySpec spec;
        spec.input_size = 1;
        spec.condition_size = 1;
        spec.channels = 1;
        spec.kernel = kernel;
        spec.head_size = 1;
        spec.gated = 0;
        spec.head_bias = 0;
        spec.dilations = dilations.data();
        spec.num_layers = 1;
        const uint32_t need = wavenet_single_array_len(1, kernel, 1, 1, false);
        std::vector<float> weights = wavenet_weight_blob(need);
        return compute->prepare_wavenet(&spec, 1, weights.data(), need, block, 0.5f);
    };
    constexpr uint32_t block = 64;
    constexpr uint32_t limit = 1u << 20;

    // Exactly at the bound: a 2^20-column ring (4 MB) is accepted.
    REQUIRE(prepare(2, limit - block, block));
    // One sample past it is refused.
    REQUIRE_FALSE(prepare(2, limit - block + 1u, block));

    // A crafted capture (kernel 3, dilation 2^30, block 64) and one whose reach
    // wraps 32 bits (kernel 3, dilation 2^31) are refused promptly.
    const auto started = std::chrono::steady_clock::now();
    REQUIRE_FALSE(prepare(3, 1u << 30, block));
    REQUIRE_FALSE(prepare(3, 1u << 31, block));
    REQUIRE(std::chrono::steady_clock::now() - started < std::chrono::seconds(1));
}

TEST_CASE("GpuCompute wavenet_forward_batch matches per-instance forwards bit-for-bit",
          "[render][gpu][compute]") {
    // Batching only changes how the work is submitted and read back. Every
    // instance's output and its carried dilation history must be exactly what
    // separate wavenet_forward() calls produce, over several streaming blocks, so
    // two devices are driven in lockstep and compared for exact equality.
    auto serial = GpuCompute::create();
    auto batched = GpuCompute::create();
    if (!serial || !serial->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);
    if (!batched || !batched->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    const BatchNet net;
    constexpr uint32_t N = 5, B = 24, blocks = 6;
    std::vector<std::vector<float>> w(N);
    for (uint32_t i = 0; i < N; ++i) {
        w[i] = net.weights(i);
        REQUIRE(serial->prepare_wavenet(net.specs, 2, w[i].data(), net.need, B, w[i].back(), i));
        REQUIRE(batched->prepare_wavenet(net.specs, 2, w[i].data(), net.need, B, w[i].back(), i));
    }
    // Batch the instances out of order to prove the routing follows `instances`.
    const uint32_t order[N] = {3, 0, 4, 1, 2};
    double peak = 0.0;
    for (uint32_t blk = 0; blk < blocks; ++blk) {
        std::vector<std::vector<float>> in(N, std::vector<float>(B)),
            a(N, std::vector<float>(B, 0.0f)), b(N, std::vector<float>(B, -7.0f));
        for (uint32_t i = 0; i < N; ++i)
            for (uint32_t t = 0; t < B; ++t)
                in[i][t] = 0.6f * std::sin(0.07f * (blk * B + t) * (i + 1)) + 0.1f * i;
        for (uint32_t i = 0; i < N; ++i)
            REQUIRE(serial->wavenet_forward(in[i].data(), a[i].data(), B, i));
        const float* ip[N];
        float* op[N];
        for (uint32_t k = 0; k < N; ++k) {
            ip[k] = in[order[k]].data();
            op[k] = b[order[k]].data();
        }
        double busy = 0.0;
        REQUIRE(batched->wavenet_forward_batch(ip, op, order, N, B, &busy));
        REQUIRE((busy == -1.0 || busy >= 0.0));
        for (uint32_t i = 0; i < N; ++i)
            for (uint32_t t = 0; t < B; ++t) {
                INFO("block " << blk << " instance " << i << " sample " << t);
                REQUIRE(std::isfinite(b[i][t]));
                REQUIRE(b[i][t] == a[i][t]);
                peak = std::max(peak, static_cast<double>(std::abs(a[i][t])));
            }
    }
    // The comparison is only meaningful if the net produced real signal.
    REQUIRE(peak > 1e-3);
}

TEST_CASE("GpuCompute wavenet_forward_group matches per-instance forwards bit-for-bit",
          "[render][gpu][compute]") {
    // A group runs every instance in shared buffers with one dispatch per pass.
    // Each instance must still produce exactly what it produces alone, over
    // several streaming blocks, with its own weights and its own head_scale.
    // One instance's head_scale argument deliberately differs from the trailing
    // float of its blob: the argument is the value that must take effect.
    // A group below the transposed-weights threshold (5) and one above it (40)
    // cover both device weight layouts, each gated and ungated (Z != C).
    const uint32_t N = GENERATE(5u, 40u);
    const bool gated = GENERATE(false, true);
    INFO("group size " << N << " gated " << gated);
    auto serial = GpuCompute::create();
    auto grouped = GpuCompute::create();
    if (!serial || !serial->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);
    if (!grouped || !grouped->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    const BatchNet net(gated);
    constexpr uint32_t B = 24, blocks = 8;
    std::vector<std::vector<float>> w(N);
    std::vector<const float*> wp(N);
    std::vector<float> scales(N);
    for (uint32_t i = 0; i < N; ++i) {
        w[i] = net.weights(i);
        wp[i] = w[i].data();
        scales[i] = (i == 2) ? -1.25f : w[i].back();
        REQUIRE(serial->prepare_wavenet(net.specs, 2, w[i].data(), net.need, B, scales[i], i));
    }
    REQUIRE(
        grouped->prepare_wavenet_group(net.specs, 2, wp.data(), net.need, scales.data(), N, B, 7));

    double peak = 0.0;
    for (uint32_t blk = 0; blk < blocks; ++blk) {
        std::vector<std::vector<float>> in(N, std::vector<float>(B)),
            a(N, std::vector<float>(B, 0.0f)), b(N, std::vector<float>(B, -7.0f));
        std::vector<const float*> ip(N);
        std::vector<float*> op(N);
        for (uint32_t i = 0; i < N; ++i) {
            for (uint32_t t = 0; t < B; ++t)
                in[i][t] = 0.6f * std::sin(0.05f * (blk * B + t) * (i + 1)) - 0.08f * i;
            ip[i] = in[i].data();
            op[i] = b[i].data();
            REQUIRE(serial->wavenet_forward(in[i].data(), a[i].data(), B, i));
        }
        double busy = 0.0;
        REQUIRE(grouped->wavenet_forward_group(ip.data(), op.data(), N, B, 7, &busy));
        REQUIRE((busy == -1.0 || busy >= 0.0));
        for (uint32_t i = 0; i < N; ++i)
            for (uint32_t t = 0; t < B; ++t) {
                INFO("block " << blk << " instance " << i << " sample " << t);
                REQUIRE(std::isfinite(b[i][t]));
                REQUIRE(b[i][t] == a[i][t]);
                peak = std::max(peak, static_cast<double>(std::abs(a[i][t])));
            }
    }
    REQUIRE(peak > 1e-3);
}

TEST_CASE("GpuCompute wavenet group rejects mismatched calls", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);
    const BatchNet net;
    constexpr uint32_t B = 16;
    const std::vector<float> w0 = net.weights(0), w1 = net.weights(1);
    const float* wp[2] = {w0.data(), w1.data()};
    const float scales[2] = {w0.back(), w1.back()};
    REQUIRE_FALSE(compute->prepare_wavenet_group(net.specs, 2, wp, net.need, scales, 0, B, 0));
    REQUIRE_FALSE(compute->prepare_wavenet_group(net.specs, 2, wp, net.need - 1, scales, 2, B, 0));
    const float* null_w[2] = {w0.data(), nullptr};
    REQUIRE_FALSE(compute->prepare_wavenet_group(net.specs, 2, null_w, net.need, scales, 2, B, 0));
    REQUIRE(compute->prepare_wavenet_group(net.specs, 2, wp, net.need, scales, 2, B, 0));

    std::vector<float> in(B, 0.2f), o0(B), o1(B);
    const float* ip[2] = {in.data(), in.data()};
    float* op[2] = {o0.data(), o1.data()};
    REQUIRE_FALSE(compute->wavenet_forward_group(ip, op, 1, B, 0));     // count mismatch
    REQUIRE_FALSE(compute->wavenet_forward_group(ip, op, 2, B * 2, 0)); // block size mismatch
    REQUIRE_FALSE(compute->wavenet_forward_group(ip, op, 2, B, 3));     // unknown group
    const float* null_in[2] = {in.data(), nullptr};
    REQUIRE_FALSE(compute->wavenet_forward_group(null_in, op, 2, B, 0));
    REQUIRE(compute->wavenet_forward_group(ip, op, 2, B, 0));
    // A group is not a per-instance plan: the single-stream API cannot reach it.
    REQUIRE_FALSE(compute->wavenet_forward(in.data(), o0.data(), B, 0));
}

TEST_CASE("GpuCompute wavenet_forward_batch rejects a bad set without advancing history",
          "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    auto reference = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);
    if (!reference || !reference->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    const BatchNet net;
    constexpr uint32_t B = 16;
    const std::vector<float> w0 = net.weights(0), w1 = net.weights(1);
    for (auto* c : {compute.get(), reference.get()}) {
        REQUIRE(c->prepare_wavenet(net.specs, 2, w0.data(), net.need, B, w0.back(), 0));
        REQUIRE(c->prepare_wavenet(net.specs, 2, w1.data(), net.need, B, w1.back(), 1));
    }
    std::vector<float> in0(B, 0.4f), in1(B, -0.3f), o0(B), o1(B), r0(B), r1(B);
    const float* ip[3] = {in0.data(), in1.data(), in0.data()};
    float* op[3] = {o0.data(), o1.data(), o0.data()};

    const uint32_t repeated[3] = {0, 1, 0};
    REQUIRE_FALSE(compute->wavenet_forward_batch(ip, op, repeated, 3, B));
    const uint32_t unprepared[2] = {0, 9};
    REQUIRE_FALSE(compute->wavenet_forward_batch(ip, op, unprepared, 2, B));
    const uint32_t valid[2] = {0, 1};
    REQUIRE_FALSE(compute->wavenet_forward_batch(ip, op, valid, 2, B * 2)); // wrong block size
    REQUIRE_FALSE(compute->wavenet_forward_batch(ip, op, valid, 0, B));
    const float* null_in[2] = {in0.data(), nullptr};
    REQUIRE_FALSE(compute->wavenet_forward_batch(null_in, op, valid, 2, B));

    // A rejected batch must leave both histories at their prepared state: the next
    // accepted block equals a fresh device's first block, sample for sample.
    for (int blk = 0; blk < 2; ++blk) {
        REQUIRE(compute->wavenet_forward_batch(ip, op, valid, 2, B));
        REQUIRE(reference->wavenet_forward(in0.data(), r0.data(), B, 0));
        REQUIRE(reference->wavenet_forward(in1.data(), r1.data(), B, 1));
        for (uint32_t t = 0; t < B; ++t) {
            REQUIRE(o0[t] == r0[t]);
            REQUIRE(o1[t] == r1[t]);
        }
    }
}

// ── Capability Report Tests ─────────────────────────────────────────────────

TEST_CASE("GpuCompute capability report", "[render][gpu][compute]") {
    auto compute = GpuCompute::create();
    if (!compute)
        pulp::test::gpu_unavailable(kNoGpu);

    // Before initialization the device is unavailable.
    REQUIRE_FALSE(compute->capabilities().available);

    if (!compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    const auto caps = compute->capabilities();
    REQUIRE(caps.available);
    REQUIRE(caps.adapter_info_authentic);
    REQUIRE_FALSE(caps.backend.empty());
    REQUIRE_FALSE(caps.adapter_type.empty());
    REQUIRE(caps.max_storage_buffer_binding_size > 0);
    REQUIRE(caps.max_buffer_size > 0);
    // Our compute kernels dispatch at workgroup_size(256).
    REQUIRE(caps.max_compute_invocations_per_workgroup >= 256u);
    REQUIRE(caps.max_compute_workgroup_size_x >= 256u);
    // Derived FFT cap is a power of two and covers the sizes the FFT tests use.
    REQUIRE(caps.max_fft_size >= 1024u);
    REQUIRE((caps.max_fft_size & (caps.max_fft_size - 1u)) == 0u);
}

// ── Device Sharing Tests ────────────────────────────────────────────────────

TEST_CASE("GpuCompute device sharing with GpuSurface", "[render][gpu][compute]") {
    auto surface = GpuSurface::create_dawn();
    if (!surface)
        pulp::test::gpu_unavailable("no GPU surface available (Dawn not built, or no adapter)");

    GpuSurface::Config config;
    config.width = 64;
    config.height = 64;
    if (!surface->initialize(config))
        pulp::test::gpu_unavailable("GPU surface would not initialize on this host");

    auto compute = GpuCompute::create();
    if (!compute)
        pulp::test::gpu_unavailable(kNoGpu);
    if (!compute->initialize_from_surface(*surface))
        pulp::test::gpu_unavailable("GPU compute could not share the GpuSurface device");
    REQUIRE(compute->is_initialized());

    // Verify compute works on the shared device
    constexpr uint32_t N = 256;
    std::vector<float> input(N * 2, 1.0f);
    std::vector<float> output(N);
    REQUIRE(compute->compute_magnitude(input.data(), output.data(), N));

    // (1 + 1i) → magnitude = sqrt(2) ≈ 1.414
    for (uint32_t i = 0; i < N; ++i) {
        REQUIRE(std::abs(output[i] - std::sqrt(2.0f)) < 1e-4f);
    }
}

TEST_CASE("GpuCompute device sharing report", "[render][gpu][compute]") {
    auto surface = GpuSurface::create_dawn();
    if (!surface)
        pulp::test::gpu_unavailable("no GPU surface available (Dawn not built, or no adapter)");

    GpuSurface::Config config;
    config.width = 64;
    config.height = 64;
    if (!surface->initialize(config))
        pulp::test::gpu_unavailable("GPU surface would not initialize on this host");

    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    auto report = compute->verify_device_sharing(*surface);

    INFO("Device sharing report: " << report.notes);
    REQUIRE(report.device_obtained);
    REQUIRE(report.second_consumer_works);
    REQUIRE(report.concurrent_submission_ok);
    REQUIRE(report.memory_pressure_ok);
    REQUIRE_FALSE(report.backend_name.empty());
}

// ── Benchmark Tests ─────────────────────────────────────────────────────────

TEST_CASE("GpuCompute benchmark magnitude", "[render][gpu][compute][benchmark]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    std::vector<uint32_t> sizes = {256, 1024, 4096, 16384, 65536, 262144, 1048576};
    auto results = compute->benchmark_magnitude(sizes, 20);

    std::printf("\n╔═══════════════════════════════════════════════════════════════════╗\n");
    std::printf("║  Magnitude Spectrum: CPU vs GPU Benchmark                       ║\n");
    std::printf("╠═══════════╦═══════════╦═══════════╦═══════════╦═════════════════╣\n");
    std::printf("║   Bins    ║  CPU (us) ║  GPU (us) ║  Speedup  ║    Winner       ║\n");
    std::printf("╠═══════════╬═══════════╬═══════════╬═══════════╬═════════════════╣\n");

    for (const auto& r : results) {
        double speedup = r.cpu_baseline_us / r.total_us;
        std::printf("║ %9u ║ %9.1f ║ %9.1f ║ %7.2fx  ║  %-14s ║\n",
            r.num_elements,
            r.cpu_baseline_us,
            r.total_us,
            speedup,
            r.gpu_faster ? "GPU" : "CPU");
    }
    std::printf("╚═══════════╩═══════════╩═══════════╩═══════════╩═════════════════╝\n\n");

    // At large sizes, GPU should eventually win (or at least not be catastrophic)
    REQUIRE(results.size() == sizes.size());
}

// ── Staging buffer pool reuse ───────────────────────────────────────────────
//
// Without the pool, compute_magnitude() created a fresh wgpu::Buffer on every
// call — steady-state GPU memory kept climbing because Dawn can't immediately
// reclaim backing storage on release, and the bench harness reveals this as an
// allocator-churn hotspot. With the StagingBufferPool, buffers of the same
// size/usage are recycled; 1000 iterations should reach steady state after the
// first 2–3 calls and produce a flat allocation profile.
//
// Verifies:
// - No correctness regression under sustained hot-loop usage
// - Call throughput stays bounded (catches OnSubmittedWorkDone leaks)
// - Wall-time does not degrade linearly with iteration count
TEST_CASE("GpuCompute magnitude hot loop reuses pool buffers",
          "[render][gpu][compute][pool]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr uint32_t N = 4096;
    std::vector<float> complex_pairs(N * 2);
    std::vector<float> magnitudes(N);
    for (uint32_t i = 0; i < N; ++i) {
        complex_pairs[i * 2]     = 3.0f;
        complex_pairs[i * 2 + 1] = 4.0f;
    }

    // Warm-up so pipeline/adapter init doesn't skew the first timed
    // segment.
    for (int i = 0; i < 5; ++i) {
        REQUIRE(compute->compute_magnitude(
            complex_pairs.data(), magnitudes.data(), N));
    }

    using Clock = std::chrono::high_resolution_clock;

    // Measure several batches and take the MEDIAN per-call time. CI runners are
    // shared; a single averaged run can be inflated by a transient host-load
    // spike (a concurrent build, another VM's GPU work), which previously made
    // this assertion flake on busy hosts. The median across batches resists a
    // one-off spike without masking a real, sustained regression.
    // Total synchronous submits = kBatches * kItersPerBatch. Each submit is a
    // blocking GPU round-trip, so this count is bounded by the ctest wall-clock
    // timeout (--timeout 120): the per-call ceiling is 120s / total_submits.
    // The 100 ms/call runaway sentinel below is only *reachable* if that ceiling
    // sits well above 100 ms — otherwise a real leak times the test out at the
    // ceiling instead of tripping the sentinel, and the flake window widens on a
    // slow/virtualized overflow runner. 5 * 100 = 500 submits → ~240 ms/call
    // ceiling, comfortably above the 100 ms sentinel. (Was 5 * 1000 = 5000 →
    // ~24 ms ceiling, below the sentinel — see #3411.)
    constexpr int kBatches = 5;
    constexpr int kItersPerBatch = 100;
    std::vector<double> per_call_us_samples;
    per_call_us_samples.reserve(kBatches);
    for (int b = 0; b < kBatches; ++b) {
        const auto t0 = Clock::now();
        for (int i = 0; i < kItersPerBatch; ++i) {
            REQUIRE(compute->compute_magnitude(
                complex_pairs.data(), magnitudes.data(), N));
        }
        const auto t1 = Clock::now();
        per_call_us_samples.push_back(
            std::chrono::duration<double, std::micro>(t1 - t0).count()
            / kItersPerBatch);
    }

    // Pooled buffers still hold the previous call's results. Feed each call a
    // different per-element input and a sentinel-filled output, so a buffer that
    // kept stale data cannot equal the reference.
    for (int round = 0; round < 4; ++round) {
        CAPTURE(round);
        for (uint32_t i = 0; i < N; ++i) {
            complex_pairs[i * 2] = 1.0f + static_cast<float>(round) + static_cast<float>(i % 13);
            complex_pairs[i * 2 + 1] =
                2.0f * static_cast<float>(round + 1) + static_cast<float>(i % 11);
        }
        std::fill(magnitudes.begin(), magnitudes.end(), -777.0f);
        REQUIRE(compute->compute_magnitude(complex_pairs.data(), magnitudes.data(), N));
        for (uint32_t i = 0; i < N; ++i) {
            const float re = complex_pairs[i * 2];
            const float im = complex_pairs[i * 2 + 1];
            INFO("bin " << i);
            REQUIRE(std::abs(magnitudes[i] - std::sqrt(re * re + im * im)) < 1e-3f);
        }
    }

    std::sort(per_call_us_samples.begin(), per_call_us_samples.end());
    const double median_us = per_call_us_samples[kBatches / 2];
    std::printf(
        "compute_magnitude pool hot-loop: median %.2f us/call over %d batches "
        "x %d iters (N=%u)\n",
        median_us, kBatches, kItersPerBatch, N);

    // Always-on runaway sentinel. This test exists to catch allocator churn or
    // a leaked OnSubmittedWorkDone submit, which manifest as orders-of-magnitude
    // slowdown — NOT a tight perf spec. 100 ms/call is unreachable without a
    // real leak yet far above any shared-runner contention, so it never
    // false-positives on a busy host. (Warm M-series steady state: ~100–500 us.)
    REQUIRE(median_us < 100000.0);

    // Tight perf gate — enforced ONLY in the dedicated, serialized perf lane
    // (PULP_PERF_STRICT=1) where the host is guaranteed GPU-quiet and not an
    // overflow/virtualized runner with no real GPU. Elsewhere the median is
    // telemetry only. See the macos-perf CI lane and #3299 capacity serialization.
    if (const char* strict = std::getenv("PULP_PERF_STRICT");
        strict && strict[0] && strict[0] != '0') {
        INFO("PULP_PERF_STRICT: enforcing tight GPU-quiet perf threshold "
             "(median_us=" << median_us << ")");
        REQUIRE(median_us < 10000.0);
    }
}

TEST_CASE("GpuCompute benchmark complex multiply", "[render][gpu][compute][benchmark]") {
    auto compute = GpuCompute::create();
    if (!compute || !compute->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    std::vector<uint32_t> sizes = {256, 1024, 4096, 16384, 65536, 262144, 1048576};
    auto results = compute->benchmark_complex_multiply(sizes, 20);

    std::printf("\n╔═══════════════════════════════════════════════════════════════════╗\n");
    std::printf("║  Complex Multiply: CPU vs GPU Benchmark                         ║\n");
    std::printf("╠═══════════╦═══════════╦═══════════╦═══════════╦═════════════════╣\n");
    std::printf("║  Elements ║  CPU (us) ║  GPU (us) ║  Speedup  ║    Winner       ║\n");
    std::printf("╠═══════════╬═══════════╬═══════════╬═══════════╬═════════════════╣\n");

    for (const auto& r : results) {
        double speedup = r.cpu_baseline_us / r.total_us;
        std::printf("║ %9u ║ %9.1f ║ %9.1f ║ %7.2fx  ║  %-14s ║\n",
            r.num_elements,
            r.cpu_baseline_us,
            r.total_us,
            speedup,
            r.gpu_faster ? "GPU" : "CPU");
    }
    std::printf("╚═══════════╩═══════════╩═══════════╩═══════════╩═════════════════╝\n\n");

    REQUIRE(results.size() == sizes.size());
}

#if defined(PULP_TEST_DAWN_FROM_PROVIDER)
#include <vellum/graphics/dawn_bootstrap.hpp>

// On Vellum's provider library (a Vellum-UI tree) Dawn's proc table is left to
// the host. A plain app on the public API, with no editor, no GPU audio and
// nothing of its own registering a bootstrap, still gets a device: the device
// layer registered the provider's bootstrap as it loaded, before any GPU object
// existed.
TEST_CASE("A plain GpuCompute consumer gets a standalone device on Vellum's provider library",
          "[render][gpu][compute][vellum-provider]") {
    std::string error;
    REQUIRE(vellum::graphics::dawn_bootstrap_is_registered(&error));
    auto compute = GpuCompute::create();
    REQUIRE(compute != nullptr);
    if (!compute->initialize_standalone())
        pulp::test::gpu_unavailable("GpuCompute::initialize_standalone() found no device");
    CHECK_FALSE(compute->device_lost());
}

TEST_CASE("A plain GpuCompute consumer shares a GpuSurface device on Vellum's provider library",
          "[render][gpu][compute][vellum-provider]") {
    std::string error;
    REQUIRE(vellum::graphics::dawn_bootstrap_is_registered(&error));
    auto surface = GpuSurface::create_dawn();
    REQUIRE(surface != nullptr);
    GpuSurface::Config config;
    config.width = 64;
    config.height = 64;
    if (!surface->initialize(config))
        pulp::test::gpu_unavailable("a headless GpuSurface did not initialize");
    auto compute = GpuCompute::create();
    REQUIRE(compute != nullptr);
    if (!compute->initialize_from_surface(*surface))
        pulp::test::gpu_unavailable("GpuCompute::initialize_from_surface() found no device");
    CHECK_FALSE(compute->device_lost());
}
#endif
