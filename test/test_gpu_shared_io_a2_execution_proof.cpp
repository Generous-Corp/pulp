#include "detail/a2_cpu_reference.hpp"
#include "detail/a2_wgsl.hpp"
#include "detail/cpu_shared_io_provider.hpp"
#include "detail/shared_io_program_session.hpp"
#include "detail/shared_io_provider_identity.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

using namespace pulp::gpu_audio::detail;

namespace {
A2ProgramSpec make_spec(A2Kind kind, std::vector<float>& weights,
                        std::array<std::uint32_t, kA2LayerCount>& kernels,
                        std::array<std::uint32_t, kA2LayerCount>& dilations,
                        std::array<std::uint32_t, kA2LayerCount>& offsets) {
    const auto c = a2_channels(kind);
    constexpr std::array<std::uint32_t, kA2LayerCount> ds{
        1, 3, 7, 17, 41, 101, 239, 1, 3, 7, 17, 41, 101, 239, 1, 13, 1, 3, 7, 17, 41, 101, 239};
    std::uint32_t offset = c;
    for (std::size_t i = 0; i < kA2LayerCount; ++i) {
        kernels[i] = i == 14 || i == 15 ? 15 : 6;
        dilations[i] = ds[i];
        offsets[i] = offset;
        offset += c * c * kernels[i] + c * c + 3 * c;
    }
    weights.assign(a2_weight_count(kind), 0.0f);
    for (std::size_t i = 0; i < weights.size(); ++i)
        weights[i] = 0.0001f * static_cast<float>((i % 17) + 1);
    weights[offset + 16 * c] = 0.125f;
    weights[offset + 16 * c + 1] = 0.75f;
    return {.kind = kind,
            .sample_rate = 48000,
            .block_size = 128,
            .kernels = kernels,
            .dilations = dilations,
            .weights = weights,
            .offsets = {.layers = offsets, .head = offset, .scale = offset + 16 * c + 1}};
}
} // namespace

TEST_CASE("A2 provider identity accepts a matched observer backend and device",
          "[gpu_audio][a2][identity]") {
    NativeRuntimeIdentity observer{.authenticated = true,
                                   .name = "Apple GPU",
                                   .backend = "Metal",
                                   .revision = "metal-registry-1",
                                   .registry_id = 1,
                                   .vendor_id = 0x106b,
                                   .device_id = 7};
    CHECK(native_runtime_identity_matches_adapter(observer, "Apple GPU", "metal", 0x106b, 7));
}

TEST_CASE("A2 provider identity rejects mismatched observer backend or device",
          "[gpu_audio][a2][identity][negative]") {
    NativeRuntimeIdentity observer{.authenticated = true,
                                   .name = "Apple GPU",
                                   .backend = "Metal",
                                   .revision = "metal-registry-1",
                                   .registry_id = 1,
                                   .vendor_id = 0x106b,
                                   .device_id = 7};
    observer.backend = "Vulkan";
    CHECK_FALSE(native_runtime_identity_matches_adapter(observer, "Apple GPU", "metal", 0x106b, 7));
    observer.backend = "Metal";
    observer.device_id = 8;
    CHECK_FALSE(native_runtime_identity_matches_adapter(observer, "Apple GPU", "metal", 0x106b, 7));
    observer.device_id = 7;
    observer.registry_id = 0;
    CHECK_FALSE(native_runtime_identity_matches_adapter(observer, "Apple GPU", "metal", 0x106b, 7));
}

TEST_CASE("A2 private execution proof is deterministic and causal", "[gpu_audio][a2][execution]") {
    for (const auto kind : {A2Kind::kLite, A2Kind::kFull}) {
        std::vector<float> weights;
        std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
        const auto spec = make_spec(kind, weights, kernels, dilations, offsets);
        REQUIRE(validate_a2_spec(spec).accepted());
        A2CpuReference first(spec), second(spec);
        REQUIRE(first.valid());
        REQUIRE(second.valid());
        std::vector<float> input(128), output(128), repeat(128);
        for (std::size_t i = 0; i < input.size(); ++i)
            input[i] = std::sin(static_cast<float>(i) * 0.17f);
        REQUIRE(first.process(input, output));
        REQUIRE(second.process(input, repeat));
        CHECK(output == repeat);
        CHECK(std::all_of(output.begin(), output.end(),
                          [](float value) { return std::isfinite(value); }));
        CHECK(output.front() != output.back());
        first.reset();
        REQUIRE(first.process(input, repeat));
        CHECK(output == repeat);
    }
}

TEST_CASE("A2 CPU proof matches immutable independent golden vectors",
          "[gpu_audio][a2][execution][golden]") {
    // These vectors come from a separately implemented scalar model fixture,
    // kept immutable so changing the production reference and the oracle
    // together cannot make this proof pass. The fixture uses the Lite topology,
    // deterministic weights from make_spec, and sin(i * .17).
    constexpr std::array<float, 8> first{0.0938058197f, 0.0938930213f, 0.0939881951f,
                                         0.0940900370f, 0.0941968113f, 0.0943063498f,
                                         0.0944163799f, 0.0945245922f};
    constexpr std::array<float, 8> second{0.0950251445f, 0.0949795693f, 0.0949475169f,
                                          0.0949283838f, 0.0949210972f, 0.0949242711f,
                                          0.0949364007f, 0.0949553996f};
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(A2Kind::kLite, weights, kernels, dilations, offsets);
    A2CpuReference reference(spec);
    REQUIRE(reference.valid());
    std::vector<float> input(spec.block_size), output(spec.block_size);
    for (std::size_t i = 0; i < input.size(); ++i)
        input[i] = std::sin(static_cast<float>(i) * 0.17f);
    REQUIRE(reference.process(input, output));
    for (std::size_t i = 0; i < first.size(); ++i)
        CHECK(output[i] == Catch::Approx(first[i]).margin(1.0e-6f));
    REQUIRE(reference.process(input, output));
    for (std::size_t i = 0; i < second.size(); ++i)
        CHECK(output[i] == Catch::Approx(second[i]).margin(1.0e-6f));
}

TEST_CASE("A2 proof carries the private WGSL execution source", "[gpu_audio][a2][execution]") {
    CHECK(kA2Wgsl.find("@compute") != std::string_view::npos);
    CHECK(kA2Wgsl.find("leaky_relu") != std::string_view::npos);
    CHECK(kA2Wgsl.find("head_weights") != std::string_view::npos);
}

TEST_CASE("A2 shader plan reserves one persistent history arena", "[gpu_audio][a2][execution]") {
    for (const auto kind : {A2Kind::kLite, A2Kind::kFull}) {
        std::vector<float> weights;
        std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
        const auto spec = make_spec(kind, weights, kernels, dilations, offsets);
        const auto plan = make_a2_shader_plan(spec);
        REQUIRE(plan.has_value());
        REQUIRE(plan->params.size() == 7u + 5u * kA2LayerCount);
        CHECK(plan->params[0] == spec.block_size);
        CHECK(plan->params[1] == a2_channels(kind));
        CHECK(plan->params[3] ==
              plan->state_samples - std::bit_ceil(15u + spec.block_size) * a2_channels(kind));
        CHECK(plan->state_samples > plan->params[3]);
        CHECK(plan->params[6] == spec.offsets.scale);
    }
}

TEST_CASE("CPU provider A2 fallback preserves causal state and lifecycle",
          "[gpu_audio][a2][cpu-provider]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(A2Kind::kLite, weights, kernels, dilations, offsets);
    auto provider = std::make_unique<CpuSharedIoArenaProvider>();
    auto program = provider->make_a2_program(spec);
    REQUIRE(program);
    SharedIoProgramSession session;
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    REQUIRE(session.prepare({std::move(provider), std::move(program)},
                            {.slots = 2,
                             .input_bytes_per_slot = bytes,
                             .output_bytes_per_slot = bytes,
                             .storage_kind = SharedIoArenaProvider::StorageKind::Staged}));

    A2CpuReference expected_reference(spec);
    REQUIRE(expected_reference.valid());
    std::vector<float> input(spec.block_size), expected(spec.block_size), actual(spec.block_size);
    for (std::size_t i = 0; i < input.size(); ++i)
        input[i] = std::sin(static_cast<float>(i) * 0.11f);

    for (std::uint64_t sequence = 0; sequence < 3; ++sequence) {
        auto lease = session.acquire_input(sequence, 0);
        REQUIRE(lease);
        std::memcpy(lease->bytes.data(), input.data(), bytes);
        REQUIRE(expected_reference.process(input, expected));
        REQUIRE(session.submit(SharedIoProgramSession::SubmitToken::admit(lease->token)));
        session.service(sequence + 1);
        const auto completion = session.pop_completion();
        REQUIRE(completion);
        REQUIRE(completion->status == SharedIoArena::CompletionStatus::RetiredSuccess);
        auto output = session.acquire_output(*completion);
        REQUIRE(output);
        std::memcpy(actual.data(), output->bytes.data(), bytes);
        CHECK(actual == expected);
        REQUIRE(session.release_output({output->token}));
    }
    REQUIRE(session.release());
}

TEST_CASE("CPU provider A2 fallback refuses sequence gaps and preserves state",
          "[gpu_audio][a2][cpu-provider][negative]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(A2Kind::kLite, weights, kernels, dilations, offsets);
    auto provider = std::make_unique<CpuSharedIoArenaProvider>();
    auto program = provider->make_a2_program(spec);
    REQUIRE(program);
    SharedIoProgramSession session;
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    REQUIRE(session.prepare({std::move(provider), std::move(program)},
                            {.slots = 2,
                             .input_bytes_per_slot = bytes,
                             .output_bytes_per_slot = bytes,
                             .storage_kind = SharedIoArenaProvider::StorageKind::Staged}));
    std::vector<float> input(spec.block_size, 0.25f);
    auto first = session.acquire_input(0, 0);
    REQUIRE(first);
    std::memcpy(first->bytes.data(), input.data(), bytes);
    REQUIRE(session.submit(SharedIoProgramSession::SubmitToken::admit(first->token)));
    session.service(1);
    const auto first_completion = session.pop_completion();
    REQUIRE(first_completion);
    auto first_output = session.acquire_output(*first_completion);
    REQUIRE(first_output);
    REQUIRE(session.release_output({first_output->token}));

    // Advance an independent scalar oracle through the accepted first block
    // and the expected continuation.  Comparing the continuation against this
    // stateful reference proves that refusing the gap did not mutate causal
    // history or silently reset the provider.
    A2CpuReference expected_reference(spec);
    REQUIRE(expected_reference.valid());
    std::vector<float> expected(spec.block_size);
    REQUIRE(expected_reference.process(input, expected));
    REQUIRE(expected_reference.process(input, expected));

    auto gap = session.acquire_input(2, 0);
    REQUIRE(gap);
    std::memcpy(gap->bytes.data(), input.data(), bytes);
    CHECK_FALSE(session.submit(SharedIoProgramSession::SubmitToken::admit(gap->token)));
    // submit() consumes and discards the refused lease, so no terminal or
    // second cancellation is possible for the gap.
    CHECK_FALSE(session.cancel(SharedIoProgramSession::SubmitToken::admit(gap->token)));
    CHECK_FALSE(session.pop_completion());

    auto continuation = session.acquire_input(1, 0);
    REQUIRE(continuation);
    std::memcpy(continuation->bytes.data(), input.data(), bytes);
    REQUIRE(session.submit(SharedIoProgramSession::SubmitToken::admit(continuation->token)));
    session.service(2);
    const auto completion = session.pop_completion();
    REQUIRE(completion);
    auto output = session.acquire_output(*completion);
    REQUIRE(output);
    std::vector<float> actual(spec.block_size);
    std::memcpy(actual.data(), output->bytes.data(), bytes);
    CHECK(actual == expected);
    REQUIRE(session.release_output({output->token}));
    REQUIRE(session.release());
}

TEST_CASE("CPU provider A2 reprime resets sequence and causal history",
          "[gpu_audio][a2][cpu-provider][reprime]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(A2Kind::kLite, weights, kernels, dilations, offsets);
    auto provider = std::make_unique<CpuSharedIoArenaProvider>();
    auto program = provider->make_a2_program(spec);
    REQUIRE(program);
    SharedIoProgramSession session;
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    REQUIRE(session.prepare({std::move(provider), std::move(program)},
                            {.slots = 2,
                             .input_bytes_per_slot = bytes,
                             .output_bytes_per_slot = bytes,
                             .storage_kind = SharedIoArenaProvider::StorageKind::Staged}));

    std::vector<float> input(spec.block_size), actual(spec.block_size), expected(spec.block_size);
    for (std::size_t i = 0; i < input.size(); ++i)
        input[i] = std::sin(static_cast<float>(i) * 0.13f);
    A2CpuReference reference(spec);
    REQUIRE(reference.valid());
    REQUIRE(reference.process(input, expected));

    auto lease = session.acquire_input(0, 0);
    REQUIRE(lease);
    std::memcpy(lease->bytes.data(), input.data(), bytes);
    REQUIRE(session.submit(SharedIoProgramSession::SubmitToken::admit(lease->token)));
    session.service(1);
    const auto completion = session.pop_completion();
    REQUIRE(completion);
    const auto output = session.acquire_output(*completion);
    REQUIRE(output);
    std::memcpy(actual.data(), output->bytes.data(), bytes);
    CHECK(actual == expected);
    REQUIRE(session.release_output({output->token}));

    REQUIRE(session.reprime_when_quiescent());
    CHECK(session.preparation_epoch() > lease->token.preparation_epoch);

    lease = session.acquire_input(0, 0);
    REQUIRE(lease);
    std::memcpy(lease->bytes.data(), input.data(), bytes);
    REQUIRE(session.submit(SharedIoProgramSession::SubmitToken::admit(lease->token)));
    session.service(2);
    const auto reprime_completion = session.pop_completion();
    REQUIRE(reprime_completion);
    const auto reprime_output = session.acquire_output(*reprime_completion);
    REQUIRE(reprime_output);
    std::memcpy(actual.data(), reprime_output->bytes.data(), bytes);
    CHECK(actual == expected);
    REQUIRE(session.release_output({reprime_output->token}));
    REQUIRE(session.release());
}

TEST_CASE("A2 arena refuses an unarmed reset without erasing causal state",
          "[gpu_audio][a2][cpu-provider][reprime][negative]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(A2Kind::kLite, weights, kernels, dilations, offsets);
    auto provider = std::make_unique<CpuSharedIoArenaProvider>();
    auto program = provider->make_a2_program(spec);
    REQUIRE(program);
    SharedIoArena arena;
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    REQUIRE(arena.prepare(*provider,
                          {.slots = 2,
                           .input_bytes_per_slot = bytes,
                           .output_bytes_per_slot = bytes,
                           .storage_kind = SharedIoArenaProvider::StorageKind::Staged},
                          std::move(program)));

    std::vector<float> input(spec.block_size), actual(spec.block_size), expected(spec.block_size);
    for (std::size_t i = 0; i < input.size(); ++i)
        input[i] = std::sin(static_cast<float>(i) * 0.19f);
    A2CpuReference reference(spec);
    REQUIRE(reference.valid());
    REQUIRE(reference.process(input, expected));

    auto lease = arena.grant_write(0);
    REQUIRE(lease);
    std::memcpy(lease->bytes.data(), input.data(), bytes);
    REQUIRE(arena.publish_written({lease->token}));
    REQUIRE(arena.submit(lease->token));
    REQUIRE(arena.drain_completions().accepted == 1);
    auto output =
        arena.acquire_output(lease->token.preparation_epoch, lease->token.stream_sequence);
    REQUIRE(output);
    std::memcpy(actual.data(), output->bytes.data(), bytes);
    CHECK(actual == expected);
    REQUIRE(arena.release_output({output->token}));

    // No retirement was armed. The common preflight must refuse before the
    // program hook can clear its causal history or sequence admission.
    CHECK_FALSE(arena.reset_when_quiescent());

    REQUIRE(reference.process(input, expected));
    lease = arena.grant_write(1);
    REQUIRE(lease);
    std::memcpy(lease->bytes.data(), input.data(), bytes);
    REQUIRE(arena.publish_written({lease->token}));
    REQUIRE(arena.submit(lease->token));
    REQUIRE(arena.drain_completions().accepted == 1);
    output = arena.acquire_output(lease->token.preparation_epoch, lease->token.stream_sequence);
    REQUIRE(output);
    std::memcpy(actual.data(), output->bytes.data(), bytes);
    CHECK(actual == expected);
    REQUIRE(arena.release_output({output->token}));
    REQUIRE(arena.release());
}

TEST_CASE("CPU provider A2 fallback handles the sequence wrap boundary",
          "[gpu_audio][a2][cpu-provider][negative]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(A2Kind::kLite, weights, kernels, dilations, offsets);
    auto provider = std::make_unique<CpuSharedIoArenaProvider>();
    auto program = provider->make_a2_program(spec);
    REQUIRE(program);
    SharedIoProgramSession session;
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    REQUIRE(session.prepare({std::move(provider), std::move(program)},
                            {.slots = 2,
                             .input_bytes_per_slot = bytes,
                             .output_bytes_per_slot = bytes,
                             .storage_kind = SharedIoArenaProvider::StorageKind::Staged}));
    std::vector<float> input(spec.block_size, 0.25f);
    for (const auto sequence : {UINT64_MAX - 1u, UINT64_MAX}) {
        auto lease = session.acquire_input(sequence, 0);
        REQUIRE(lease);
        std::memcpy(lease->bytes.data(), input.data(), bytes);
        REQUIRE(session.submit(SharedIoProgramSession::SubmitToken::admit(lease->token)));
        session.service(sequence);
        const auto completion = session.pop_completion();
        REQUIRE(completion);
        auto output = session.acquire_output(*completion);
        REQUIRE(output);
        REQUIRE(session.release_output({output->token}));
    }
    auto wrapped = session.acquire_input(0, 0);
    REQUIRE(wrapped);
    CHECK_FALSE(session.submit(SharedIoProgramSession::SubmitToken::admit(wrapped->token)));
    CHECK_FALSE(session.cancel(SharedIoProgramSession::SubmitToken::admit(wrapped->token)));
    REQUIRE(session.release());
}
