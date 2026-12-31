#include <catch2/catch_test_macros.hpp>

#include <pulp/gpu_audio/gpu_stft.hpp>
#include <pulp/signal/fft.hpp>
#include <pulp/signal/windowing.hpp>

#include "support/allow_software_gpu_audio.hpp"
#include "support/fake_gpu_compute.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <vector>
#include "support/gpu_device_expectation.hpp"

using namespace pulp::gpu_audio;
using pulp::signal::WindowFunction;

namespace {

// A lane with no compute device must SKIP, out loud, and never `return`: Catch2
// records a bare early return as a PASS, so a GPU-less runner would report this
// file green having asserted nothing about GpuStft at all.
constexpr const char* kNoGpu =
    "no GPU compute device available (Skia/Dawn not built, or no adapter)";

}  // namespace

TEST_CASE("GpuStft analyze magnitude matches CPU windowed FFT", "[gpu_audio][stft][gpu]") {
    const pulp::test::ScopedSoftwareGpuAudio software;
    constexpr uint32_t FFT = 512;
    GpuStft st;
    REQUIRE(st.prepare(FFT, WindowFunction::Type::hann));
    if (!st.gpu_available())
        pulp::test::gpu_unavailable(kNoGpu);

    std::vector<float> frame(FFT);
    for (uint32_t i = 0; i < FFT; ++i) frame[i] = std::sin(0.05f * i) + 0.3f * std::cos(0.017f * i);

    std::vector<float> spec(FFT * 2);
    REQUIRE(st.analyze(frame.data(), spec.data()));

    // CPU reference: window the frame, forward FFT, magnitude.
    const auto& w = st.window();
    std::vector<std::complex<float>> cpu(FFT);
    for (uint32_t i = 0; i < FFT; ++i) cpu[i] = std::complex<float>(frame[i] * w[i], 0.0f);
    pulp::signal::Fft fft(static_cast<int>(FFT));
    fft.forward(cpu.data());

    for (uint32_t i = 0; i < FFT; ++i) {
        const float gpu_mag = std::sqrt(spec[i * 2] * spec[i * 2] + spec[i * 2 + 1] * spec[i * 2 + 1]);
        const float cpu_mag = std::abs(cpu[i]);
        REQUIRE(std::abs(gpu_mag - cpu_mag) < 1e-2f * (1.0f + cpu_mag));
    }
}

TEST_CASE("GpuStft analyze/synthesize overlap-add reconstructs (COLA)", "[gpu_audio][stft][gpu]") {
    const pulp::test::ScopedSoftwareGpuAudio software;
    constexpr uint32_t FFT = 256, HOP = 128;  // Hann at 50% overlap → COLA
    GpuStft st;
    REQUIRE(st.prepare(FFT, WindowFunction::Type::hann));
    if (!st.gpu_available())
        pulp::test::gpu_unavailable(kNoGpu);

    constexpr int NF = 12;
    const int L = (NF - 1) * static_cast<int>(HOP) + static_cast<int>(FFT);
    std::vector<float> input(L);
    for (int i = 0; i < L; ++i) input[i] = std::sin(0.07f * i) + 0.3f * std::sin(0.013f * i);

    std::vector<float> output(L, 0.0f), frame(FFT), spec(FFT * 2), recon(FFT);
    for (int f = 0; f < NF; ++f) {
        for (uint32_t i = 0; i < FFT; ++i) frame[i] = input[f * HOP + i];
        REQUIRE(st.analyze(frame.data(), spec.data()));
        REQUIRE(st.synthesize(spec.data(), recon.data()));
        for (uint32_t i = 0; i < FFT; ++i) output[f * HOP + i] += recon[i];
    }

    // Interior is covered by full overlap → output == C * input (perfect
    // reconstruction up to the window's COLA constant). Measure C once, then
    // require every interior sample matches — normalization-agnostic.
    const int lo = static_cast<int>(FFT), hi = L - static_cast<int>(FFT);
    const int mid = (lo + hi) / 2;
    REQUIRE(std::abs(input[mid]) > 0.05f);
    const float c = output[mid] / input[mid];
    REQUIRE(c > 0.1f);  // sane, nonzero reconstruction
    for (int n = lo; n < hi; ++n) {
        REQUIRE(std::abs(output[n] - c * input[n]) < 1e-2f * (1.0f + std::abs(c * input[n])));
    }
}

TEST_CASE("GpuStft rejects non-power-of-two", "[gpu_audio][stft][gpu]") {
    GpuStft st;
    REQUIRE_FALSE(st.prepare(300));
}

// A borrowed device that is lost, or re-initialized under the STFT, must not
// run the STFT's work: the analysis/synthesis would land on state the old
// prepare never set up. Driven by a scripted device, so it runs on every host.
TEST_CASE("GpuStft refuses a lost or re-initialized shared device",
          "[gpu_audio][stft][device-loss]") {
    constexpr uint32_t FFT = 64;
    pulp::test::FakeGpuCompute device;
    GpuStft st;
    REQUIRE(st.prepare(FFT, WindowFunction::Type::hann, 0.0f, &device));

    std::vector<float> frame(FFT, 0.5f), spec(FFT * 2, -1.0f), out(FFT, -1.0f);
    // Positive control: a live device runs both directions.
    REQUIRE(st.device_usable());
    REQUIRE(st.analyze(frame.data(), spec.data()));
    REQUIRE(st.synthesize(spec.data(), out.data()));
    REQUIRE(device.fft_calls() == 2u);

    SECTION("device loss") {
        device.lose_device();
    }
    SECTION("generation change without loss") {
        device.reinitialize();
        REQUIRE_FALSE(device.device_lost());
    }
    CHECK_FALSE(st.device_usable());
    std::fill(spec.begin(), spec.end(), -1.0f);
    std::fill(out.begin(), out.end(), -1.0f);
    CHECK_FALSE(st.analyze(frame.data(), spec.data()));
    CHECK_FALSE(st.synthesize(frame.data(), out.data()));
    CHECK(device.fft_calls() == 2u); // refused before reaching the device
    CHECK(std::all_of(spec.begin(), spec.end(), [](float v) { return v == 0.0f; }));
    CHECK(std::all_of(out.begin(), out.end(), [](float v) { return v == 0.0f; }));

    // Re-preparing against the device's current generation resumes.
    if (!device.device_lost()) {
        REQUIRE(st.prepare(FFT, WindowFunction::Type::hann, 0.0f, &device));
        CHECK(st.device_usable());
        CHECK(st.analyze(frame.data(), spec.data()));
    }
}

// Without any device the STFT keeps its old contract: it reports failure and
// leaves the caller's buffers alone. Only a refused (lost or re-initialized)
// device writes silence.
TEST_CASE("GpuStft without a device leaves outputs untouched", "[gpu_audio][stft][device-loss]") {
    GpuStft st; // never prepared: no device
    std::vector<float> frame(64, 0.5f), spec(128, -1.0f), out(64, -1.0f);
    CHECK_FALSE(st.analyze(frame.data(), spec.data()));
    CHECK_FALSE(st.synthesize(spec.data(), out.data()));
    CHECK(std::all_of(spec.begin(), spec.end(), [](float v) { return v == -1.0f; }));
    CHECK(std::all_of(out.begin(), out.end(), [](float v) { return v == -1.0f; }));
}
