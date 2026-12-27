#include "detail/a2_running_facts.hpp"
#include "detail/a2_wgsl.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <string>
#include <vector>

using namespace pulp::gpu_audio::detail;

namespace {

struct Model {
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    std::vector<float> weights;
    A2ProgramSpec spec;

    explicit Model(A2Kind kind, std::uint32_t block_size = 128, float weight = 0.5f)
        : dilations{1,   3,   7, 17, 41, 101, 239, 1,  3,  7,   17, 41,
                    101, 239, 1, 13, 1,  3,   7,   17, 41, 101, 239},
          weights(a2_weight_count(kind), weight) {
        const auto c = a2_channels(kind);
        std::uint32_t offset = c;
        for (std::size_t i = 0; i < kA2LayerCount; ++i) {
            kernels[i] = i == 14 || i == 15 ? 15 : 6;
            offsets[i] = offset;
            offset += c * c * kernels[i] + c * c + 3 * c;
        }
        spec = {.kind = kind,
                .sample_rate = 48000,
                .block_size = block_size,
                .kernels = kernels,
                .dilations = dilations,
                .weights = weights,
                .offsets = {.layers = offsets, .head = offset, .scale = offset + 16 * c + 1}};
    }
    Model(const Model&) = delete;
};

bool lower_hex(std::string_view text, std::size_t digits) {
    return text.size() == digits && std::ranges::all_of(text, [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

} // namespace

TEST_CASE("A2 program hash names the shape and not the weights", "[gpu_audio][a2][facts]") {
    const Model lite(A2Kind::kLite), full(A2Kind::kFull), small(A2Kind::kLite, 64),
        other_weights(A2Kind::kLite, 128, 0.25f);
    const auto hash = a2_program_sha256(lite.spec);
    REQUIRE(lower_hex(hash, 64));
    CHECK(hash == a2_program_sha256(lite.spec));
    CHECK(hash == a2_program_sha256(other_weights.spec));
    CHECK(hash != a2_program_sha256(full.spec));
    CHECK(hash != a2_program_sha256(small.spec));

    auto refused = lite.spec;
    refused.block_size = 0;
    CHECK(a2_program_sha256(refused).empty());
}

TEST_CASE("A2 source stamp admits only a build that recorded its commit",
          "[gpu_audio][a2][facts]") {
    const auto stamp = a2_source_stamp();
    INFO("revision=" << stamp.revision << " modified=" << stamp.modified);
    // Either a full commit, or nothing and never clean.
    if (stamp.revision.empty())
        CHECK(stamp.modified);
    else
        CHECK(lower_hex(stamp.revision, 40));
}

TEST_CASE("A2 machine facts are read on macOS and empty elsewhere", "[gpu_audio][a2][facts]") {
    const auto machine = a2_machine();
    INFO("model=" << machine.hardware_model << " build=" << machine.macos_build);
#if defined(__APPLE__)
    CHECK_FALSE(machine.hardware_model.empty());
    CHECK_FALSE(machine.macos_build.empty());
    CHECK(machine.macos_build.find('\0') == std::string::npos);
#else
    CHECK(machine.hardware_model.empty());
    CHECK(machine.macos_build.empty());
#endif
}
