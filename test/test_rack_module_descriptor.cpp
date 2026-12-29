#include <pulp/format/rack/module_descriptor.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>

namespace {
int failures = 0;

void check(bool passed, const char* label) {
    if (!passed) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", label);
    }
}
} // namespace

int main() {
    using namespace pulp::format::rack;
    check(volts::kPitchRefHz == 261.6256f, "C4 reference");
    check(volts::kLfoRefHz == 2.0f, "clock reference");
    check(volts::voct_to_hz(0.0f) == volts::kPitchRefHz, "default reference");
    double maximum_relative_error = 0.0;
    double maximum_partition_error = 0.0;
    double maximum_repeat_error = 0.0;
    constexpr std::size_t count = 4097;
    constexpr std::array<std::size_t, 8> blocks{0, 1, 7, 31, 256, 3, 1024, 511};
    for (float reference : {volts::kPitchRefHz, volts::kLfoRefHz}) {
        for (int octave = -10; octave <= 10; ++octave) {
            check(volts::voct_to_hz(static_cast<float>(octave), reference) ==
                      std::ldexp(reference, octave),
                  "integer octave");
        }
        std::array<float, count> whole{}, split{};
        auto voltage = [](std::size_t i) { return -10.0f + 20.0f * float(i) / float(count - 1); };
        for (std::size_t i = 0; i < count; ++i) {
            whole[i] = volts::voct_to_hz(voltage(i), reference);
            const double expected = double(reference) * std::exp2(double(voltage(i)));
            const double error = std::abs(double(whole[i]) / expected - 1.0);
            check(std::isfinite(whole[i]) && error <= 2e-7, "fractional octave");
            maximum_relative_error = std::max(maximum_relative_error, error);
        }
        std::size_t offset = 0, block = 0;
        while (offset < count) {
            const auto frames = std::min(blocks[block++ % blocks.size()], count - offset);
            for (std::size_t i = offset; i < offset + frames; ++i)
                split[i] = volts::voct_to_hz(voltage(i), reference);
            offset += frames;
        }
        for (std::size_t i = 0; i < count; ++i) {
            const float repeated = volts::voct_to_hz(voltage(i), reference);
            maximum_partition_error = std::max(maximum_partition_error,
                                               std::abs(double(whole[i]) - split[i]));
            maximum_repeat_error = std::max(maximum_repeat_error,
                                            std::abs(double(whole[i]) - repeated));
            check(whole[i] == split[i], "partition equality");
            check(whole[i] == repeated, "repeat equality");
        }
    }
    check(std::isnan(volts::voct_to_hz(std::numeric_limits<float>::quiet_NaN())),
          "NaN conversion");
    check(std::isinf(volts::voct_to_hz(std::numeric_limits<float>::infinity())),
          "infinite conversion");
    check(volts::voct_to_hz(0.0f) == volts::kPitchRefHz, "finite conversion after nonfinite");
    check(std::abs(mm_to_px(kPanelHeightMm) - 380.0) < 1e-12, "panel height");
    for (int hp : {1, 8, 16, 84}) {
        ModuleDescriptor descriptor;
        descriptor.hp = hp;
        check(std::abs(descriptor.width_mm() - double(hp) * 5.08) < 1e-12, "module width");
        check(std::abs(mm_to_px(hp_to_mm(hp)) - double(hp) * 15.0) < 1e-12,
              "HP pixel width");
    }
    check(volts::kAudioPeak == 5.0f && volts::kCvUnipolar == 10.0f &&
              volts::kCvBipolar == 5.0f && volts::kGateHigh == 10.0f &&
              volts::kSchmittLow == 0.1f && volts::kSchmittHigh == 1.0f,
          "voltage standards");
    std::printf("conversions=8194 max_relative_error=%.17g partition_hz=%.17g repeat_hz=%.17g failures=%d\n",
                maximum_relative_error, maximum_partition_error, maximum_repeat_error, failures);
    return failures == 0 ? 0 : 1;
}
