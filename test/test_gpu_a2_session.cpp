#include <pulp/gpu_audio/gpu_a2.hpp>

#include "detail/gpu_a2_session_access.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

using namespace pulp::gpu_audio;

namespace {
// The position the GPU itself holds. A build without Dawn has no provider.
std::optional<std::uint32_t> gpu_position(detail::DawnSharedIoProvider* provider) {
#if defined(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
    return provider ? provider->read_a2_position_for_testing() : std::nullopt;
#else
    (void)provider;
    return std::nullopt;
#endif
}

constexpr auto kNoDeadline = GpuA2Session::kNoDeadline;
std::size_t weight_count(const GpuA2Kind kind) {
    const auto channels = kind == GpuA2Kind::Lite ? 3u : 8u;
    return 179u * channels * channels + 86u * channels + 2u;
}

GpuA2Session::Config config(GpuA2Kind kind = GpuA2Kind::Lite) {
    static std::vector<float> lite(weight_count(GpuA2Kind::Lite), 0.0f);
    static std::vector<float> full(weight_count(GpuA2Kind::Full), 0.0f);
    return {.kind = kind,
            .sample_rate = 48'000,
            .block_size = 128,
            .weights = kind == GpuA2Kind::Lite ? std::span<const float>(lite)
                                               : std::span<const float>(full),
            .slots = 2};
}

std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

bool physical_a2_required() {
    const auto* required = std::getenv("PULP_GPU_A2_REQUIRE_PHYSICAL");
    if (required == nullptr)
        required = std::getenv("PULP_REQUIRE_GPU_A2");
    return required != nullptr && required[0] != '\0' && required[0] != '0';
}

} // namespace

TEST_CASE("A2 session rejects unsupported public configurations before provider creation",
          "[gpu_audio][a2][session]") {
    auto c = config();
    c.weights = {};
    CHECK(GpuA2Session::create(c).error == GpuA2SessionError::InvalidConfig);
    c = config();
    c.sample_rate = 44'100;
    CHECK(GpuA2Session::create(c).error == GpuA2SessionError::InvalidConfig);
    c = config();
    c.weights = std::span<const float>(c.weights.data(), c.weights.size() - 1);
    CHECK(GpuA2Session::create(c).error == GpuA2SessionError::InvalidConfig);
    c = config();
    c.slots = 1;
    CHECK(GpuA2Session::create(c).error == GpuA2SessionError::InvalidConfig);
    c = config(GpuA2Kind::Full);
    c.slots = 65;
    CHECK(GpuA2Session::create(c).error == GpuA2SessionError::InvalidConfig);
    c = config(GpuA2Kind::Full);
    // The oldest six-tap, dilation-239 input must fit alongside the block.
    c.block_size = (1u << 20) - 5u * 239u;
    CHECK(GpuA2Session::create(c).error == GpuA2SessionError::InvalidConfig);
    c = config();
    c.block_size = 0;
    CHECK(GpuA2Session::create(c).error == GpuA2SessionError::InvalidConfig);
    c = config();
    c.block_size = 1u << 20;
    CHECK(GpuA2Session::create(c).error == GpuA2SessionError::InvalidConfig);
    c = config();
    std::vector<float> nonfinite(c.weights.begin(), c.weights.end());
    nonfinite.front() = std::numeric_limits<float>::quiet_NaN();
    c.weights = nonfinite;
    CHECK(GpuA2Session::create(c).error == GpuA2SessionError::InvalidConfig);
    c = config(static_cast<GpuA2Kind>(255));
    CHECK(GpuA2Session::create(c).error == GpuA2SessionError::InvalidConfig);
}

TEST_CASE("A2 session fails when finite weights produce a non-finite sample",
          "[gpu_audio][a2][session]") {
    // The last two weights are the head's bias and scale. A bias of one keeps
    // the largest finite sample; a bias of two overflows.
    const auto [bias, finite] = GENERATE(std::pair{1.0f, true}, std::pair{2.0f, false});
    CAPTURE(bias);
    auto c = config();
    std::vector<float> weights(c.weights.size(), 0.0f);
    weights[weights.size() - 2] = bias;
    weights.back() = std::numeric_limits<float>::max();
    c.weights = weights;
    const auto result = GpuA2Session::create(c);
    if (!result.session) {
        CHECK(result.error == GpuA2SessionError::ProviderUnavailable);
        if (physical_a2_required())
            FAIL("physical A2 was requested but its provider did not start");
        SKIP("no authenticated A2 provider");
    }
    REQUIRE(result);
    auto& session = *result.session;
    const std::array<float, 128> input{};
    std::array<float, 128> output{};
    output.fill(42.0f);
    for (std::uint64_t sequence = 0; sequence < 2; ++sequence)
        REQUIRE(session.submit_block(input, sequence, kNoDeadline));
    for (std::uint64_t sequence = 0; sequence < 2; ++sequence) {
        std::optional<GpuA2BlockResult> block;
        for (const auto end = now_ns() + 5'000'000'000; !block && now_ns() < end;) {
            (void)session.service(now_ns());
            block = session.receive(output);
            if (!block)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(block);
        CHECK(block->sequence == sequence);
        CHECK(block->status ==
              (finite ? GpuA2BlockStatus::GpuDelivered : GpuA2BlockStatus::ProviderFailed));
    }
    CHECK(std::ranges::all_of(output, [&](float x) {
        return x == (finite ? std::numeric_limits<float>::max() : 42.0f);
    }));
    CHECK(session.failed() == !finite);
    CHECK(session.submit_block(input, 2, kNoDeadline) == finite);
    CHECK(session.release());
}

TEST_CASE("A2 session is fail-closed when the authenticated provider is unavailable",
          "[gpu_audio][a2][session]") {
    const auto result = GpuA2Session::create(config());
    if (result.session) {
        CHECK(result);
        CHECK(result.session->prepared());
        CHECK(result.session->kind() == GpuA2Kind::Lite);
        CHECK(result.session->block_size() == 128);
        CHECK(result.session->epoch() != 0);
        CHECK(result.session->release());
        return;
    }
    CHECK(result.error == GpuA2SessionError::ProviderUnavailable);
}

TEST_CASE("A2 session keeps one stream's sequence and epoch ownership isolated",
          "[gpu_audio][a2][session]") {
    using Access = detail::GpuA2SessionAccess;
    detail::DawnSharedIoProvider* provider = nullptr;
    const auto result =
        Access::create(config(), detail::DawnSharedIoProvider::Fault::None, &provider, true);
    if (!result.session) {
        CHECK(result.error == GpuA2SessionError::ProviderUnavailable);
        return;
    }
    REQUIRE(result);
    auto& session = *result.session;
    const auto first_epoch = session.epoch();
    const auto proof = Access::provider_identity(session);
    if (physical_a2_required())
        REQUIRE(proof);
    if (proof) {
        CHECK(Access::identity_current(session, *proof));
        auto invalid = *proof;
        invalid.provider.native_runtime_authenticated = false;
        CHECK_FALSE(Access::identity_current(session, invalid));
        invalid = *proof;
        invalid.provider.authenticated = false;
        CHECK_FALSE(Access::identity_current(session, invalid));
        invalid = *proof;
        invalid.device_owner_generation = 0;
        CHECK_FALSE(Access::identity_current(session, invalid));
        invalid.device_owner_generation = proof->device_owner_generation + 1;
        CHECK_FALSE(Access::identity_current(session, invalid));
    }
    std::array<float, 128> input{};
    std::array<float, 128> output{};
    CHECK_FALSE(session.submit_block({}, 7, kNoDeadline));
    CHECK_FALSE(session.submit_block(std::span(input).first(127), 7, kNoDeadline));
    CHECK(session.outstanding_blocks() == 0);
    CHECK_FALSE(session.submit_block(input, 7, 0)); // an unknown deadline
    CHECK(session.outstanding_blocks() == 0);
    REQUIRE(session.submit_block(input, 7, 1));
    CHECK_FALSE(session.submit_block(input, 9, kNoDeadline));
    CHECK(session.outstanding_blocks() == 1);

    const auto end = now_ns() + 2'000'000'000;
    while (session.service(now_ns()) == 0 && now_ns() < end)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    output.fill(42.0f);
    CHECK_FALSE(session.receive({}));
    CHECK_FALSE(session.receive(std::span(output).first(127)));
    CHECK(output.front() == 42.0f);
    CHECK(session.outstanding_blocks() == 1);
    std::array<float, 129> oversized{};
    oversized.fill(42.0f);
    auto completion = session.receive(oversized);
    REQUIRE(completion);
    REQUIRE(completion->status == GpuA2BlockStatus::GpuDelivered);
    CHECK(completion->epoch == first_epoch);
    CHECK(completion->sequence == 7);
    CHECK(completion->late);
    CHECK(oversized.front() == 0.0f);
    CHECK(oversized[127] == 0.0f);
    CHECK(oversized.back() == 42.0f);
    CHECK(session.outstanding_blocks() == 0);

    REQUIRE(session.reset(100, 33));
    CHECK(gpu_position(provider) == 33u);
    CHECK(session.epoch() != first_epoch);
    if (proof) {
        CHECK_FALSE(Access::identity_current(session, *proof));
        const auto renewed = Access::provider_identity(session);
        REQUIRE(renewed);
        CHECK(Access::identity_current(session, *renewed));
    }
    CHECK_FALSE(session.submit_block(input, 7, kNoDeadline));
    REQUIRE(session.submit_block(input, 100, kNoDeadline));
    completion.reset();
    for (int attempt = 0; attempt < 500 && !completion; ++attempt) {
        (void)session.service(now_ns());
        completion = session.receive(output);
        if (!completion)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(completion);
    CHECK(completion->epoch == session.epoch());
    CHECK(completion->sequence == 100);
    CHECK(gpu_position(provider) == 33u + input.size());
    CHECK_FALSE(completion->late);
    CHECK(completion->status == GpuA2BlockStatus::GpuDelivered);
    CHECK_FALSE(session.failed());
    REQUIRE(session.release_bounded(0));
    CHECK_FALSE(Access::provider_identity(session));
}
