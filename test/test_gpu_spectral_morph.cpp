#include <catch2/catch_test_macros.hpp>

#include <pulp/gpu_audio/gpu_spectral_freeze.hpp>
#include <pulp/gpu_audio/gpu_spectral_morph.hpp>
#include <pulp/render/gpu_compute.hpp>
#include <pulp/signal/fft.hpp>

#include "support/allow_software_gpu_audio.hpp"
#include "support/fake_gpu_compute.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <memory>
#include <vector>
#include "support/gpu_device_expectation.hpp"

using namespace pulp::gpu_audio;

namespace {
// A lane with no compute device must SKIP, out loud, and never `return`. Catch2
// records a bare early return as a PASS, so a GPU-less runner would report this
// whole file green having asserted nothing about the spectral effects at all.
constexpr const char* kNoGpu =
    "no GPU compute device available (Skia/Dawn not built, or no adapter)";

// Magnitude of frame `x` at FFT bin `k`.
float mag_at(const std::vector<float>& x, uint32_t k) {
    std::vector<std::complex<float>> s(x.size());
    for (std::size_t i = 0; i < x.size(); ++i) s[i] = std::complex<float>(x[i], 0.0f);
    pulp::signal::Fft fft(static_cast<int>(x.size()));
    fft.forward(s.data());
    return std::abs(s[k]);
}
uint32_t peak_bin(const std::vector<float>& x) {
    std::vector<std::complex<float>> s(x.size());
    for (std::size_t i = 0; i < x.size(); ++i) s[i] = std::complex<float>(x[i], 0.0f);
    pulp::signal::Fft fft(static_cast<int>(x.size()));
    fft.forward(s.data());
    uint32_t best = 0; float bm = 0.0f;
    for (uint32_t k = 1; k < x.size() / 2; ++k) {
        const float m = std::abs(s[k]);
        if (m > bm) { bm = m; best = k; }
    }
    return best;
}
}  // namespace

TEST_CASE("GpuSpectralMorph blends two spectra", "[gpu_audio][spectral][gpu]") {
    const pulp::test::ScopedSoftwareGpuAudio software;
    constexpr uint32_t FFT = 512, KA = 15, KB = 40;
    GpuSpectralMorph m;
    REQUIRE(m.prepare(FFT));
    if (!m.gpu_available())
        pulp::test::gpu_unavailable(kNoGpu);

    std::vector<float> fa(FFT), fb(FFT);
    for (uint32_t i = 0; i < FFT; ++i) {
        fa[i] = std::sin(2.0f * 3.14159265f * KA * i / FFT);
        fb[i] = std::sin(2.0f * 3.14159265f * KB * i / FFT);
    }
    REQUIRE(m.capture_a(fa.data()));
    REQUIRE(m.capture_b(fb.data()));
    REQUIRE(m.ready());

    std::vector<float> out0(FFT), out1(FFT), outm(FFT);
    REQUIRE(m.render(0.0f, out0.data()));
    REQUIRE(m.render(1.0f, out1.data()));
    REQUIRE(m.render(0.5f, outm.data()));

    // Endpoints recover each captured sound's frequency.
    REQUIRE(peak_bin(out0) == KA);
    REQUIRE(peak_bin(out1) == KB);

    // Midpoint contains BOTH frequencies (each at least a fraction of the
    // endpoint energy — a true blend, not a switch).
    const float ref = mag_at(out0, KA);  // A's energy at KA
    REQUIRE(ref > 0.0f);
    REQUIRE(mag_at(outm, KA) > 0.2f * ref);
    REQUIRE(mag_at(outm, KB) > 0.2f * ref);
}

TEST_CASE("GpuSpectralMorph render before capture fails", "[gpu_audio][spectral][gpu]") {
    const pulp::test::ScopedSoftwareGpuAudio software;
    GpuSpectralMorph m;
    REQUIRE(m.prepare(256));
    if (!m.gpu_available())
        pulp::test::gpu_unavailable(kNoGpu);
    std::vector<float> out(256, 0.0f);
    REQUIRE_FALSE(m.render(0.5f, out.data()));  // neither endpoint captured
}

// SF-4: spectral effects thread a shared_device so siblings reuse one Dawn
// device instead of each spinning up a private one (the prerequisite for later
// cross-effect batching). A freeze and a morph on the SAME GpuCompute must both
// work independently and correctly.
TEST_CASE("GpuSpectralFreeze and GpuSpectralMorph share one device",
          "[gpu_audio][spectral][gpu]") {
    const pulp::test::ScopedSoftwareGpuAudio software;
    constexpr uint32_t FFT = 512, HOP = 128, KF = 21, KA = 15, KB = 40;

    auto device = pulp::render::GpuCompute::create();
    if (!device || !device->initialize_standalone())
        pulp::test::gpu_unavailable(kNoGpu);

    GpuSpectralFreeze fz;
    GpuSpectralMorph mo;
    REQUIRE(fz.prepare(FFT, HOP, pulp::signal::WindowFunction::Type::hann, device.get()));
    REQUIRE(mo.prepare(FFT, pulp::signal::WindowFunction::Type::hann, device.get()));
    REQUIRE(fz.gpu_available());
    REQUIRE(mo.gpu_available());

    std::vector<float> ff(FFT), fa(FFT), fb(FFT);
    for (uint32_t i = 0; i < FFT; ++i) {
        ff[i] = std::sin(2.0f * 3.14159265f * KF * i / FFT);
        fa[i] = std::sin(2.0f * 3.14159265f * KA * i / FFT);
        fb[i] = std::sin(2.0f * 3.14159265f * KB * i / FFT);
    }

    REQUIRE(fz.capture(ff.data()));
    REQUIRE(mo.capture_a(fa.data()));
    REQUIRE(mo.capture_b(fb.data()));

    // Interleave the two effects on the shared device — neither corrupts the
    // other's spectral state.
    std::vector<float> fo(FFT), mA(FFT), mB(FFT);
    REQUIRE(fz.render(fo.data()));
    REQUIRE(mo.render(0.0f, mA.data()));
    REQUIRE(mo.render(1.0f, mB.data()));
    REQUIRE(fz.render(fo.data()));

    REQUIRE(peak_bin(fo) == KF);
    REQUIRE(peak_bin(mA) == KA);
    REQUIRE(peak_bin(mB) == KB);
}

TEST_CASE("GpuSpectralMorph refuses a lost or re-initialized shared device",
          "[gpu_audio][morph][device-loss]") {
    constexpr uint32_t N = 64;
    pulp::test::FakeGpuCompute device;
    GpuSpectralMorph morph;
    REQUIRE(morph.prepare(N, pulp::signal::WindowFunction::Type::hann, &device));

    std::vector<float> a(N, 0.5f), b(N, -0.25f), out(N, -1.0f);
    // Positive control: both captures and a render run on a live device.
    REQUIRE(morph.device_usable());
    REQUIRE(morph.capture_a(a.data()));
    REQUIRE(morph.capture_b(b.data()));
    REQUIRE(morph.render(0.5f, out.data()));
    const auto calls = device.fft_calls();

    SECTION("device loss") {
        device.lose_device();
    }
    SECTION("generation change without loss") {
        device.reinitialize();
    }
    CHECK_FALSE(morph.device_usable());
    std::fill(out.begin(), out.end(), -1.0f);
    CHECK_FALSE(morph.render(0.5f, out.data()));
    CHECK(std::all_of(out.begin(), out.end(), [](float v) { return v == 0.0f; }));
    CHECK_FALSE(morph.capture_a(a.data()));
    CHECK(device.fft_calls() == calls);
}
