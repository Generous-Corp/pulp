#include "detail/a2_cpu_reference.hpp"
#include "detail/a2_wgsl.hpp"
#include "detail/cpu_shared_io_provider.hpp"
#include "detail/shared_io_compute_plan.hpp"
#include "detail/shared_io_program_session.hpp"
#include "support/a2_golden_vectors.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace pulp::gpu_audio::detail;

namespace {
// Access through the factory's erased type must not bypass ledger admission or
// quiescence, even if a caller retains an observer before transferring ownership.
template <typename Program>
concept DirectSubmit = requires(
    Program& program, SharedIoArenaProvider& provider, SharedIoArenaProvider::SlotResources& slot,
    SharedIoArena::SlotToken token,
    std::shared_ptr<SharedIoTerminalInbox> inbox) { program.submit(provider, slot, token, inbox); };
template <typename Program>
concept DirectReprime = requires(Program& program) { program.reprime_when_quiescent(); };
template <typename Program>
concept DirectRelease = requires(Program& program) { program.release(); };

static_assert(!DirectSubmit<SharedIoPreparedProgram>);
static_assert(!DirectReprime<SharedIoPreparedProgram>);
static_assert(!DirectRelease<SharedIoPreparedProgram>);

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

TEST_CASE("CPU A2 provider exposes the same authenticated calibration identity",
          "[gpu_audio][a2][cpu-provider][identity]") {
    CpuSharedIoArenaProvider provider;
    const auto reported = provider.provider_identity();
    const auto* calibration = provider.calibration_identity_view();
    REQUIRE(calibration != nullptr);
    CHECK(reported.authenticated);
    CHECK(calibration->authenticated);
    CHECK(calibration->provider == reported.provider);
    CHECK(calibration->provider_revision == reported.provider_revision);
    CHECK(calibration->adapter_name == reported.adapter_name);
    CHECK(calibration->adapter_backend == reported.adapter_backend);
}

TEST_CASE("CPU A2 provider is rejected by explicit realtime admission",
          "[gpu_audio][a2][cpu-provider][realtime]") {
    CpuSharedIoArenaProvider provider;
    CHECK_FALSE(provider.provider_capabilities().realtime_safe);
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(A2Kind::kLite, weights, kernels, dilations, offsets);
    auto program = provider.make_a2_program(spec);
    REQUIRE(program);
    SharedIoComputePlan plan;
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    CHECK_FALSE(plan.prepare(provider,
                             {.slots = 1,
                              .input_bytes_per_slot = bytes,
                              .output_bytes_per_slot = bytes,
                              .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
                              .realtime_required = true},
                             std::move(program)));
    CHECK_FALSE(plan.prepared());
}

TEST_CASE("A2 CPU instances produce repeatable output after reset", "[gpu_audio][a2][execution]") {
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
    using namespace pulp::test::a2_golden;
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(A2Kind::kLite, weights, kernels, dilations, offsets);
    REQUIRE(spec.block_size == kFrames);
    REQUIRE(spec.sample_rate == 48000);
    A2CpuReference reference(spec);
    REQUIRE(reference.valid());
    const auto input = make_input();
    for (std::size_t block = 0; block < kExpected.size(); ++block) {
        std::array<float, kFrames> output{};
        REQUIRE(reference.process(input, output));
        for (std::size_t frame = 0; frame < kFrames; ++frame) {
            CAPTURE(block, frame);
            CHECK(output[frame] == Catch::Approx(kExpected[block][frame]).margin(kMargin));
        }
    }
}

TEST_CASE("A2 oldest tap crosses a block only in the owning stream",
          "[gpu_audio][a2][execution][golden]") {
    using namespace pulp::test::a2_golden::layer0;
    for (const auto kind : {A2Kind::kLite, A2Kind::kFull}) {
        std::vector<float> weights;
        std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
        const auto spec = make_spec(kind, weights, kernels, dilations, offsets);
        set_weights(weights, offsets.front(), spec.offsets.head);
        A2CpuReference stream(spec), peer(spec);
        Block out{};
        REQUIRE(stream.process(kInput, out));
        CHECK(out == kSilence);
        REQUIRE(peer.process(kSilence, out));
        CHECK(out == kSilence);
        REQUIRE(stream.process(kSilence, out));
        CHECK(out == kContinuation);
        REQUIRE(stream.process(kInput, out));
        stream.reset();
        REQUIRE(stream.process(kSilence, out));
        CHECK(out == kSilence);
    }
}

TEST_CASE("A2 shader specialization and history layout agree with the model",
          "[gpu_audio][a2][execution]") {
    for (const auto kind : {A2Kind::kLite, A2Kind::kFull}) {
        std::vector<float> weights;
        std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
        auto spec = make_spec(kind, weights, kernels, dilations, offsets);
        const auto channels = a2_channels(kind);
        auto invalid = spec;
        invalid.block_size = 0;
        CHECK(a2_shader_source(invalid).empty());
        invalid = spec;
        invalid.weights = {};
        CHECK(a2_shader_source(invalid).empty());
        for (const auto frames : {32u, 64u, 65u, 128u, 256u, 512u, 1024u}) {
            CAPTURE(channels, frames);
            spec.block_size = frames;
            const auto source = a2_shader_source(spec);
            CHECK(source.starts_with("const c: u32 = " + std::to_string(channels) +
                                     "u; const frames: u32 = " + std::to_string(frames) + "u;"));
            CHECK(source.ends_with(kA2Wgsl));
            CHECK(source.find("const tile_size: u32 = 64u;") != std::string::npos);
            const auto plan = make_a2_shader_plan(spec);
            REQUIRE(plan.has_value());
            const auto& p = plan->params;
            REQUIRE(p.size() == 7u + 5u * kA2LayerCount);
            CHECK(p[0] == frames);
            CHECK(p[1] == channels);
            CHECK(p[2] == 0u);
            CHECK(p[5] == spec.offsets.head);
            CHECK(p[6] == spec.offsets.scale);
            std::uint32_t next = 0;
            for (std::size_t layer = 0; layer < kA2LayerCount; ++layer) {
                CAPTURE(layer);
                const auto i = 7u + 5u * layer;
                CHECK(p[i] == kernels[layer]);
                CHECK(p[i + 1] == dilations[layer]);
                CHECK(p[i + 2] == offsets[layer]);
                CHECK(p[i + 3] == next);
                const auto columns = p[i + 4] + 1u;
                CHECK(std::has_single_bit(columns));
                CHECK(columns == std::bit_ceil(frames + (kernels[layer] - 1u) * dilations[layer]));
                next += columns * channels;
            }
            CHECK(p[3] == next);
            CHECK(std::has_single_bit(p[4] + 1u));
            CHECK(p[4] + 1u == std::bit_ceil(frames + 15u));
            CHECK(plan->state_samples == next + (p[4] + 1u) * channels);
        }
    }
}

TEST_CASE("CPU A2 bounds the padded layer and head rings before allocation",
          "[gpu_audio][a2][cpu-provider]") {
    const auto kind = GENERATE(A2Kind::kLite, A2Kind::kFull);
    CAPTURE(kind);
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    auto spec = make_spec(kind, weights, kernels, dilations, offsets);
    CpuSharedIoArenaProvider provider;

    // One more frame takes both layouts from 30 to 33 MiB. Lite doubles the head
    // and three layers with reach 15. Full doubles three layers with reach 205.
    // Omitting the head would let both oversized layouts pass.
    spec.block_size = kind == A2Kind::kLite ? 65536u - 15u : 32768u - 205u;
    REQUIRE(validate_a2_spec(spec).accepted());
    REQUIRE(provider.make_a2_program(spec));
    ++spec.block_size;
    REQUIRE(validate_a2_spec(spec).error == A2SpecError::ResourceOverflow);
    CHECK_FALSE(provider.make_a2_program(spec));
    CHECK_FALSE(A2CpuReference(spec).valid());

    // The longest layer reaches 5 * 239 frames. Preserve the per-layer error at its limit.
    spec.block_size = 1'047'380u;
    CHECK(validate_a2_spec(spec).error == A2SpecError::ResourceOverflow);
    ++spec.block_size;
    CHECK(validate_a2_spec(spec).error == A2SpecError::InvalidDilations);
}

TEST_CASE("CPU A2 accepts exactly one logical stream per program",
          "[gpu_audio][a2][cpu-provider]") {
    const auto kind = GENERATE(A2Kind::kLite, A2Kind::kFull);
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    auto spec = make_spec(kind, weights, kernels, dilations, offsets);
    CpuSharedIoArenaProvider provider;
    for (const auto count : {0u, 2u}) {
        CAPTURE(kind, count);
        spec.stream_instances = count;
        CHECK(validate_a2_spec(spec).error == A2SpecError::InvalidShape);
        CHECK_FALSE(provider.make_a2_program(spec));
    }
    spec.stream_instances = 1;
    REQUIRE(provider.make_a2_program(spec));
}

TEST_CASE("CPU A2 session matches independent multi-block goldens and preserves lifecycle",
          "[gpu_audio][a2][cpu-provider][golden]") {
    using namespace pulp::test::a2_golden;
    const auto kind = GENERATE(A2Kind::kLite, A2Kind::kFull);
    const auto& expected = kind == A2Kind::kLite ? kExpected : kExpectedFull;
    const auto input = make_input();
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(kind, weights, kernels, dilations, offsets);
    REQUIRE(spec.block_size == kFrames);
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

    for (std::size_t sequence = 0; sequence < expected.size(); ++sequence) {
        CAPTURE(kind, sequence);
        auto lease = session.acquire_input(sequence, 0);
        REQUIRE(lease);
        std::memcpy(lease->bytes.data(), input.data(), bytes);
        const auto token = SharedIoProgramSession::SubmitToken::admit(lease->token);
        REQUIRE(session.submit(token));
        if (sequence == 0) {
            SECTION("duplicate submit before service") {
                CHECK_FALSE(session.submit(token));
            }
            SECTION("cancel after submit before service") {
                CHECK_FALSE(session.cancel(token));
            }
            CHECK_FALSE(session.reprime_when_quiescent());
        }
        REQUIRE(session.service(sequence + 1) == 1);
        const auto completion = session.pop_completion();
        REQUIRE(completion);
        CHECK(completion->token.slot == token.slot);
        CHECK(session.service(sequence + 1) == 0);
        CHECK_FALSE(session.pop_completion());
        REQUIRE(completion->status == SharedIoArena::CompletionStatus::RetiredSuccess);
        auto output = session.acquire_output(*completion);
        REQUIRE(output);
        std::array<float, kFrames> actual{};
        std::memcpy(actual.data(), output->bytes.data(), bytes);
        for (std::size_t frame = 0; frame < kFrames; ++frame) {
            CAPTURE(frame);
            CHECK(std::abs(actual[frame] - expected[sequence][frame]) <= kMargin);
        }
        REQUIRE(session.release_output({output->token}));
    }
    REQUIRE(session.reprime_when_quiescent());
    REQUIRE(session.release());
}

TEST_CASE("CPU A2 cannot reclaim an unpopped completion to fill the delivery ring",
          "[gpu_audio][a2][cpu-provider][ownership]") {
    using Session = SharedIoProgramSession;
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(A2Kind::kLite, weights, kernels, dilations, offsets);
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    Session session;
    auto provider = std::make_unique<CpuSharedIoArenaProvider>();
    auto program = provider->make_a2_program(spec);
    REQUIRE(session.prepare({std::move(provider), std::move(program)},
                            {.slots = 1,
                             .input_bytes_per_slot = bytes,
                             .output_bytes_per_slot = bytes,
                             .storage_kind = SharedIoArenaProvider::StorageKind::Staged}));

    // Two unconsumed records would fill this ring. Exercise a further wrap
    // while alternating normal disposal with expiry before service.
    for (std::uint64_t sequence = 1; sequence <= 6; ++sequence) {
        CAPTURE(sequence);
        auto input = session.acquire_input(sequence, 0);
        REQUIRE(input);
        std::memset(input->bytes.data(), 0, bytes);
        const auto token = Session::SubmitToken::admit(input->token);
        REQUIRE(session.submit(token));
        const bool expire = sequence % 2 == 0;
        if (expire) {
            REQUIRE(session.expire_delivery({token}));
            CHECK_FALSE(session.discard_completion({token}));
            CHECK_FALSE(session.acquire_input(sequence + 1, 0));
        }
        REQUIRE(session.service(sequence) == 1);
        CHECK_FALSE(session.discard_completion({token}));
        CHECK_FALSE(session.expire_delivery({token}));
        CHECK_FALSE(session.acquire_input(sequence + 1, 0));
        CHECK_FALSE(session.reprime_when_quiescent());
        auto completed = session.pop_completion();
        REQUIRE(completed);
        REQUIRE(completed->token.slot == token.slot);
        CHECK_FALSE(session.pop_completion());
        if (expire)
            CHECK_FALSE(session.acquire_output(*completed));
        REQUIRE(session.discard_completion(*completed));
        CHECK_FALSE(session.discard_completion(*completed));
    }
    REQUIRE(session.reprime_when_quiescent());
    REQUIRE(session.release());
}

TEST_CASE("CPU A2 admissions and outputs belong to one session lifetime",
          "[gpu_audio][a2][cpu-provider][ownership]") {
    using Session = SharedIoProgramSession;
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(A2Kind::kLite, weights, kernels, dilations, offsets);
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    const auto prepare = [&](Session& session) {
        auto provider = std::make_unique<CpuSharedIoArenaProvider>();
        auto program = provider->make_a2_program(spec);
        REQUIRE(session.prepare({std::move(provider), std::move(program)},
                                {.slots = 1,
                                 .input_bytes_per_slot = bytes,
                                 .output_bytes_per_slot = bytes,
                                 .storage_kind = SharedIoArenaProvider::StorageKind::Staged}));
        const auto input = session.acquire_input(0, 0);
        REQUIRE(input);
        std::memset(input->bytes.data(), 0, bytes);
        return Session::SubmitToken::admit(input->token);
    };
    const bool reconstruct = GENERATE(false, true);
    CAPTURE(reconstruct);
    std::optional<Session> original;
    const auto first = prepare(original.emplace());
    REQUIRE(original->submit(first));
    REQUIRE(original->service(1) == 1);
    const auto foreign = original->pop_completion();
    REQUIRE(foreign);
    auto held = original->acquire_output(*foreign);
    REQUIRE(held);
    const auto release = SharedIoArena::ReleaseRecord{held->token};
    held.reset();

    Session other;
    if (reconstruct) {
        const auto* address = &*original;
        REQUIRE(original->release_output(release));
        REQUIRE(original->release());
        original.emplace();
        REQUIRE(&*original == address);
    }
    auto& owner = reconstruct ? *original : other;
    const auto local = prepare(owner);
    CHECK(first.slot != local.slot);
    CHECK(first.ticket != local.ticket);
    CHECK_FALSE(owner.submit(first));
    CHECK_FALSE(owner.cancel(first));
    CHECK_FALSE(owner.submit({first.slot, 0}));
    CHECK_FALSE(owner.cancel({first.slot, 0}));
    auto mixed = local;
    mixed.ticket = first.ticket;
    CHECK_FALSE(owner.cancel(mixed));
    CHECK_FALSE(owner.submit(mixed));
    REQUIRE(owner.submit(local));
    REQUIRE(owner.service(1) == 1);
    const auto ready = owner.pop_completion();
    REQUIRE(ready);
    auto swapped = *ready;
    swapped.token.ticket = foreign->token.ticket;
    CHECK_FALSE(owner.acquire_output(swapped));
    CHECK_FALSE(owner.expire_delivery(swapped));
    CHECK_FALSE(owner.discard_completion(swapped));
    CHECK_FALSE(owner.acquire_output(*foreign));
    CHECK_FALSE(owner.expire_delivery(*foreign));
    CHECK_FALSE(owner.discard_completion(*foreign));
    const auto output = owner.acquire_output(*ready);
    REQUIRE(output);
    CHECK(output->token == local.slot);
    CHECK_FALSE(owner.release_output(release));
    CHECK_FALSE(owner.acquire_input(1, 0));
    REQUIRE(owner.release_output({output->token}));
    const auto next = owner.acquire_input(1, 0);
    REQUIRE(next);
    REQUIRE(owner.cancel(Session::SubmitToken::admit(next->token)));
    REQUIRE(owner.release());
    if (!reconstruct) {
        REQUIRE(original->release_output(release));
        REQUIRE(original->release());
    }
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

TEST_CASE("CPU A2 refuses pool reuse until a fresh epoch resets causal history",
          "[gpu_audio][a2][cpu-provider][reprime]") {
    const auto kind = GENERATE(A2Kind::kLite, A2Kind::kFull);
    CAPTURE(kind);
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(kind, weights, kernels, dilations, offsets);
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

    const auto epoch = lease->token.preparation_epoch;
    REQUIRE_FALSE(session.reprime_when_quiescent(SharedIoHistoryPolicy::KeepForPool));
    REQUIRE(session.preparation_epoch() == epoch);
    // Once retirement begins the existing stream cannot be reused, even at
    // its next sequence. Only a fresh epoch can grant another input lease.
    CHECK_FALSE(session.acquire_input(1, 0));
    CHECK_FALSE(session.acquire_input(0, 0));
    REQUIRE_FALSE(session.reprime_when_quiescent(SharedIoHistoryPolicy::KeepForPool));
    CHECK(session.preparation_epoch() == epoch);

    REQUIRE(session.reprime_when_quiescent(SharedIoHistoryPolicy::Reset));
    CHECK(session.preparation_epoch() > epoch);

    lease = session.acquire_input(0, 0);
    REQUIRE(lease);
    CHECK_FALSE(session.submit(completion->token));
    CHECK_FALSE(session.cancel(completion->token));
    std::memcpy(lease->bytes.data(), input.data(), bytes);
    REQUIRE(session.submit(SharedIoProgramSession::SubmitToken::admit(lease->token)));
    session.service(2);
    const auto reprime_completion = session.pop_completion();
    REQUIRE(reprime_completion);
    CHECK_FALSE(session.acquire_output(*completion));
    const auto reprime_output = session.acquire_output(*reprime_completion);
    REQUIRE(reprime_output);
    CHECK_FALSE(session.release_output({output->token}));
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

TEST_CASE("CPU A2 rejects duplicate and foreign slot capabilities before preparation",
          "[gpu_audio][a2][cpu-provider][a2-slots]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(A2Kind::kLite, weights, kernels, dilations, offsets);
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    CpuSharedIoArenaProvider provider, foreign;
    auto program = provider.make_a2_program(spec);
    REQUIRE(program);
    SharedIoArenaProvider::SlotResources slot, other;
    SharedIoArenaProvider::SlotBufferHandle handle, foreign_handle;
    REQUIRE(provider.create_slot(0, bytes, bytes, slot));
    REQUIRE(foreign.create_slot(1, bytes, bytes, other));
    REQUIRE(provider.acquire_slot_buffers(slot, handle));
    REQUIRE(foreign.acquire_slot_buffers(other, foreign_handle));
    CHECK_FALSE(program->prepare(provider, std::array{handle, foreign_handle}));
    CHECK_FALSE(program->prepare(provider, std::array{handle, handle}));
    REQUIRE(program->prepare(provider, std::array{handle}));
    program.reset();
    provider.retire_slot(slot);
    provider.destroy_slot(slot);
    foreign.retire_slot(other);
    foreign.destroy_slot(other);
}

TEST_CASE("CPU A2 rejects stale capabilities when a physical slot is replaced",
          "[gpu_audio][a2][cpu-provider][a2-slots]") {
    const auto kind = GENERATE(A2Kind::kLite, A2Kind::kFull);
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(kind, weights, kernels, dilations, offsets);
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    CpuSharedIoArenaProvider provider;
    auto program = provider.make_a2_program(spec);
    REQUIRE(program);
    SharedIoArenaProvider::SlotResources slot;
    SharedIoArenaProvider::SlotBufferHandle original, replacement;
    REQUIRE(provider.create_slot(0, bytes, bytes, slot));
    REQUIRE(provider.acquire_slot_buffers(slot, original));
    provider.retire_slot(slot);
    CHECK_FALSE(program->prepare(provider, std::array{original}));
    provider.destroy_slot(slot);
    REQUIRE(provider.create_slot(0, bytes, bytes, slot));
    REQUIRE(provider.acquire_slot_buffers(slot, replacement));
    CHECK(replacement.generation != original.generation);
    CHECK_FALSE(program->prepare(provider, std::array{original}));
    // Simulate address reuse independently of the allocator.
    auto stale = replacement;
    stale.generation = original.generation;
    CHECK_FALSE(program->prepare(provider, std::array{stale}));
    REQUIRE(program->prepare(provider, std::array{replacement}));
    program.reset();
    provider.retire_slot(slot);
    provider.destroy_slot(slot);
}

TEST_CASE("CPU A2 refuses a program from a previous provider at the same address",
          "[gpu_audio][a2][cpu-provider][ownership][a2-lifetime]") {
    const auto kind = GENERATE(A2Kind::kLite, A2Kind::kFull);
    const bool retain_token = GENERATE(false, true);
    const bool prepare_directly = GENERATE(false, true);
    CAPTURE(kind, retain_token, prepare_directly);
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(kind, weights, kernels, dilations, offsets);
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    const SharedIoArena::Config config{.slots = 1,
                                       .input_bytes_per_slot = bytes,
                                       .output_bytes_per_slot = bytes,
                                       .storage_kind = SharedIoArenaProvider::StorageKind::Staged};
    std::optional<CpuSharedIoArenaProvider> provider(std::in_place);
    auto stale = provider->make_a2_program(spec);
    REQUIRE(stale);
    SharedIoArenaProvider::SlotResources slot;
    SharedIoArenaProvider::SlotBufferHandle handle;
    REQUIRE(provider->create_slot(0, bytes, bytes, slot));
    REQUIRE(provider->acquire_slot_buffers(slot, handle));
    if (prepare_directly)
        REQUIRE(stale->prepare(*provider, std::array{handle}));
    auto token = handle.lifetime.lock();
    REQUIRE(token);
    if (!retain_token)
        token.reset();
    provider->retire_slot(slot);
    provider->destroy_slot(slot);
    const auto* address = &*provider;
    provider.reset();
    CHECK(handle.has_lifetime() == retain_token);
    if (prepare_directly)
        CHECK_FALSE(stale->reprime_when_quiescent());
    provider.emplace();
    REQUIRE(&*provider == address);
    if (prepare_directly)
        CHECK_FALSE(stale->reprime_when_quiescent());

    SharedIoArena arena;
    REQUIRE_FALSE(arena.prepare(*provider, config, std::move(stale)));
    REQUIRE_FALSE(arena.prepared());
    REQUIRE_FALSE(arena.retiring());
    REQUIRE(provider->stats().slots_created == 1);
    REQUIRE(provider->stats().slots_destroyed == 1);

    auto fresh = provider->make_a2_program(spec);
    REQUIRE(fresh);
    REQUIRE(arena.prepare(*provider, config, std::move(fresh)));
    auto input = arena.grant_write(0);
    REQUIRE(input);
    std::memset(input->bytes.data(), 0, bytes);
    REQUIRE(arena.publish_written({input->token}));
    REQUIRE(arena.submit(input->token));
    REQUIRE(arena.drain_completions().accepted == 1);
    CHECK(provider->stats().retired_success == 1);
    REQUIRE(arena.discard(input->token));
    REQUIRE(arena.release());
    CHECK(provider->stats().slots_destroyed == 2);
}

TEST_CASE("CPU A2 preserves cross-slot history through foreign preparation rollback",
          "[gpu_audio][a2][cpu-provider][a2-slots][golden][a2-rollback]") {
    using namespace pulp::test::a2_golden;
    const auto kind = GENERATE(A2Kind::kLite, A2Kind::kFull);
    enum class Transfer { None, Fresh, Prepared };
    const auto transfer = GENERATE(Transfer::None, Transfer::Fresh, Transfer::Prepared);
    CAPTURE(kind, transfer);
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(kind, weights, kernels, dilations, offsets);
    layer0::set_weights(weights, offsets[0], spec.offsets.head);
    constexpr auto bytes = kFrames * sizeof(float);
    const SharedIoArena::Config config{.slots = 2,
                                       .input_bytes_per_slot = bytes,
                                       .output_bytes_per_slot = bytes,
                                       .storage_kind = SharedIoArenaProvider::StorageKind::Staged};
    const auto submit = [&](SharedIoArena& arena, std::uint64_t sequence,
                            const layer0::Block& input) {
        auto lease = arena.grant_write(sequence);
        REQUIRE(lease);
        std::memcpy(lease->bytes.data(), input.data(), bytes);
        REQUIRE(arena.publish_written({lease->token}));
        REQUIRE(arena.submit(lease->token));
        return lease->token;
    };
    const auto consume = [&](SharedIoArena& arena, SharedIoArena::SlotToken token,
                             const layer0::Block& expected) {
        auto output = arena.acquire_output(token.preparation_epoch, token.stream_sequence);
        REQUIRE(output);
        REQUIRE(output->token == token);
        layer0::Block actual{};
        std::memcpy(actual.data(), output->bytes.data(), bytes);
        CHECK(actual == expected);
        REQUIRE(arena.release_output({token}));
    };

    CpuSharedIoArenaProvider first, second;
    SharedIoArena a, b;
    auto program = first.make_a2_program(spec);
    REQUIRE(program);
    REQUIRE(a.prepare(first, config, std::move(program)));
    const auto impulse = submit(a, 1, layer0::kInput);
    REQUIRE(impulse.slot == 0);
    REQUIRE(first.has_accepted_work());

    if (transfer != Transfer::None) {
        // Rollback must finish before destruction or any service of the origin provider.
        SharedIoArena rejected;
        auto foreign = first.make_a2_program(spec);
        REQUIRE(foreign);
        SharedIoArenaProvider::SlotResources extra;
        if (transfer == Transfer::Prepared) {
            SharedIoArenaProvider::SlotBufferHandle handle;
            REQUIRE(first.create_slot(config.slots, bytes, bytes, extra));
            REQUIRE(first.acquire_slot_buffers(extra, handle));
            REQUIRE(foreign->prepare(first, std::array{handle}));
        }
        REQUIRE_FALSE(rejected.prepare(second, config, std::move(foreign)));
        CHECK_FALSE(rejected.prepared());
        CHECK_FALSE(rejected.retiring());
        REQUIRE(second.stats().slots_created == config.slots);
        REQUIRE(second.stats().slots_destroyed == config.slots);
        REQUIRE(first.has_accepted_work());
        if (transfer == Transfer::Prepared) {
            first.retire_slot(extra);
            first.destroy_slot(extra);
        }
    }

    auto peer = second.make_a2_program(spec);
    REQUIRE(peer);
    REQUIRE(b.prepare(second, config, std::move(peer)));
    const auto silent = submit(b, 1, layer0::kSilence);
    REQUIRE(first.has_accepted_work());
    const auto continuation = submit(a, 2, layer0::kSilence);
    REQUIRE(continuation.slot == 1);
    REQUIRE(a.drain_completions().accepted == 2);
    REQUIRE(first.stats().retired_success == 2);
    REQUIRE(b.drain_completions().accepted == 1);
    consume(a, impulse, layer0::kSilence);
    consume(a, continuation, layer0::kContinuation);
    consume(b, silent, layer0::kSilence);
    REQUIRE(a.release());
    REQUIRE(b.release());
    CHECK(first.stats().slots_created == first.stats().slots_destroyed);
    CHECK(second.stats().slots_created == second.stats().slots_destroyed);
}

TEST_CASE("CPU A2 isolates stream history and rejects forged arena admissions",
          "[gpu_audio][a2][cpu-provider][a2-slots][golden]") {
    using namespace pulp::test::a2_golden;
    const auto kind = GENERATE(A2Kind::kLite, A2Kind::kFull);
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(kind, weights, kernels, dilations, offsets);
    layer0::set_weights(weights, offsets[0], spec.offsets.head);
    constexpr auto bytes = kFrames * sizeof(float);
    const SharedIoArena::Config config{.slots = 2,
                                       .input_bytes_per_slot = bytes,
                                       .output_bytes_per_slot = bytes,
                                       .storage_kind = SharedIoArenaProvider::StorageKind::Staged};
    CpuSharedIoArenaProvider first(
        {.fault = CpuSharedIoArenaProvider::Fault::RejectBeforeSubmit, .fault_slot = 1});
    CpuSharedIoArenaProvider second;
    SharedIoArena a, b;
    auto program = first.make_a2_program(spec);
    REQUIRE(program);
    CHECK(dynamic_cast<CpuSharedIoArenaProvider::Kernel*>(program.get()) == nullptr);
    REQUIRE(a.prepare(first, config, std::move(program)));
    auto other = second.make_a2_program(spec);
    REQUIRE(other);
    REQUIRE(b.prepare(second, config, std::move(other)));

    const auto consume = [&](SharedIoArena& arena, SharedIoArena::SlotToken token,
                             const layer0::Block& expected) {
        REQUIRE(arena.drain_completions().accepted == 1);
        auto output = arena.acquire_output(token.preparation_epoch, token.stream_sequence);
        REQUIRE(output);
        CHECK(output->token == token);
        layer0::Block actual{};
        std::memcpy(actual.data(), output->bytes.data(), bytes);
        CHECK(actual == expected);
        REQUIRE(arena.release_output({token}));
    };
    for (std::uint64_t sequence = 1; sequence <= 2; ++sequence) {
        CAPTURE(kind, sequence);
        auto left = a.grant_write(sequence);
        auto right = b.grant_write(sequence);
        REQUIRE(left);
        REQUIRE(right);
        const auto& input = sequence == 1 ? layer0::kInput : layer0::kSilence;
        std::memcpy(left->bytes.data(), input.data(), bytes);
        std::memcpy(right->bytes.data(), layer0::kSilence.data(), bytes);
        REQUIRE(a.publish_written({left->token}));
        REQUIRE(b.publish_written({right->token}));

        // Same slot, generation, epoch and sequence, different owning stream.
        auto forged = left->token;
        forged.arena_id = right->token.arena_id;
        REQUIRE(forged == right->token);
        CHECK_FALSE(a.submit(forged));
        forged = left->token;
        ++forged.preparation_epoch;
        CHECK_FALSE(a.submit(forged));
        forged = left->token;
        ++forged.slot_generation;
        CHECK_FALSE(a.submit(forged));
        forged = left->token;
        ++forged.slot;
        CHECK_FALSE(a.submit(forged));
        CHECK(first.stats().submissions == sequence - 1);
        CHECK(a.drain_completions().accepted == 0);
        REQUIRE(a.submit(left->token));
        REQUIRE(b.submit(right->token));
        if (sequence == 1) {
            // Slot zero is occupied. A real provider refusal on the other slot
            // must leave the continuation and its sequence available for retry.
            auto refused = a.grant_write(2);
            REQUIRE(refused);
            REQUIRE(refused->token.slot == 1);
            std::memcpy(refused->bytes.data(), layer0::kSilence.data(), bytes);
            REQUIRE(a.publish_written({refused->token}));
            CHECK_FALSE(a.submit(refused->token));
            CHECK(first.stats().refused_submissions == 1);
        }
        consume(b, right->token, layer0::kSilence);
        consume(a, left->token, sequence == 1 ? layer0::kSilence : layer0::kContinuation);
    }
    CHECK(first.stats().submissions == 2);
    CHECK(a.rejected_terminal_callbacks() == 0);
    REQUIRE(a.release());
    REQUIRE(b.release());
}

TEST_CASE("CPU A2 retirement respects reserved and ready inbox credits",
          "[gpu_audio][a2][cpu-provider][ownership]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(A2Kind::kLite, weights, kernels, dilations, offsets);
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    CpuSharedIoArenaProvider provider;
    auto program = provider.make_a2_program(spec);
    REQUIRE(program);
    SharedIoArena arena;
    REQUIRE(arena.prepare(provider,
                          {.slots = 1,
                           .input_bytes_per_slot = bytes,
                           .output_bytes_per_slot = bytes,
                           .storage_kind = SharedIoArenaProvider::StorageKind::Staged},
                          std::move(program)));
    auto lease = arena.grant_write(0);
    REQUIRE(lease);
    std::memset(lease->bytes.data(), 0, bytes);
    REQUIRE(arena.publish_written({lease->token}));
    REQUIRE(arena.submit(lease->token));
    arena.begin_retirement();
    CHECK(provider.has_accepted_work());
    CHECK_FALSE(arena.reset_when_quiescent());
    provider.poll();
    REQUIRE_FALSE(provider.has_accepted_work());
    CHECK_FALSE(arena.reset_when_quiescent());
    CHECK(arena.preparation_epoch() == lease->token.preparation_epoch);

    SECTION("reset waits for both terminal delivery and output disposal") {
        REQUIRE(arena.drain_completions().accepted == 1);
        CHECK_FALSE(arena.reset_when_quiescent());
        REQUIRE(arena.discard(lease->token));
        REQUIRE(arena.reset_when_quiescent());
        CHECK(arena.preparation_epoch() > lease->token.preparation_epoch);
    }
    SECTION("release drains the ready terminal before destroying the slot") {
        CHECK(provider.stats().slots_destroyed == 0);
    }
    REQUIRE(arena.release());
    CHECK(provider.stats().retired_success == 1);
    CHECK(provider.stats().slots_destroyed == 1);
}

TEST_CASE("CPU A2 refuses non-block logical lengths before exposing an unwritten tail",
          "[gpu_audio][a2][cpu-provider][a2-extents]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(A2Kind::kLite, weights, kernels, dilations, offsets);
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    CpuSharedIoArenaProvider provider;
    for (const auto input : {bytes - sizeof(float), bytes, bytes + sizeof(float)}) {
        for (const auto output : {bytes - sizeof(float), bytes, bytes + sizeof(float)}) {
            auto program = provider.make_a2_program(spec);
            REQUIRE(program);
            SharedIoArenaProvider::SlotResources slot;
            SharedIoArenaProvider::SlotBufferHandle handle;
            REQUIRE(provider.create_slot(0, input, output, slot));
            REQUIRE(provider.acquire_slot_buffers(slot, handle));
            std::memset(slot.output, 0x5a, output);
            const bool exact = input == bytes && output == bytes;
            CHECK(program->prepare(provider, std::array{handle}) == exact);
            CHECK(slot.output[output - 1] == std::byte{0x5a});
            program.reset();
            provider.retire_slot(slot);
            provider.destroy_slot(slot);
        }
    }
}
