#include "detail/a2_cpu_reference.hpp"
#include "detail/dawn_shared_io_provider.hpp"
#include "detail/shared_io_arena.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include "support/gpu_device_expectation.hpp"

#ifndef PULP_GPU_AUDIO_EXPECTED_DAWN_SHA
#define PULP_GPU_AUDIO_EXPECTED_DAWN_SHA ""
#endif

using namespace pulp::gpu_audio::detail;

namespace {
A2ProgramSpec make_spec(std::vector<float>& weights,
                        std::array<std::uint32_t, kA2LayerCount>& kernels,
                        std::array<std::uint32_t, kA2LayerCount>& dilations,
                        std::array<std::uint32_t, kA2LayerCount>& offsets) {
    constexpr std::array<std::uint32_t, kA2LayerCount> ds{
        1, 3, 7, 17, 41, 101, 239, 1, 3, 7, 17, 41, 101, 239, 1, 13, 1, 3, 7, 17, 41, 101, 239};
    constexpr auto kind = A2Kind::kLite;
    constexpr auto channels = a2_channels(kind);
    std::uint32_t offset = channels;
    for (std::size_t i = 0; i < kA2LayerCount; ++i) {
        kernels[i] = i == 14 || i == 15 ? 15 : 6;
        dilations[i] = ds[i];
        offsets[i] = offset;
        offset += channels * channels * kernels[i] + channels * channels + 3 * channels;
    }
    weights.assign(a2_weight_count(kind), 0.0f);
    for (std::size_t i = 0; i < weights.size(); ++i)
        weights[i] = 0.0001f * static_cast<float>((i % 17) + 1);
    weights[offset + 16 * channels] = 0.125f;
    weights[offset + 16 * channels + 1] = 0.75f;
    return {.kind = kind,
            .sample_rate = 48000,
            .block_size = 64,
            .kernels = kernels,
            .dilations = dilations,
            .weights = weights,
            .offsets = {.layers = offsets, .head = offset, .scale = offset + 16 * channels + 1}};
}

struct Block {
    std::array<float, 64> input{};
    std::array<float, 64> expected{};
};
} // namespace

TEST_CASE("Dawn A2 provider executes parallel blocks with ordered causal history",
          "[gpu_audio][shared_io][a2][dawn]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
        .enable_a2_position_probe_for_testing = true,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 provider unavailable: " + created.reason);
    REQUIRE(created.provider);
    auto* provider = created.provider.get();
    auto program = provider->make_a2_program(spec);
    REQUIRE(program);

    SharedIoArena arena;
    REQUIRE(arena.prepare(*created.provider,
                          {.slots = 2,
                           .input_bytes_per_slot = spec.block_size * sizeof(float),
                           .output_bytes_per_slot = spec.block_size * sizeof(float),
                           .storage_kind = SharedIoArenaProvider::StorageKind::Staged},
                          std::move(program)));

    A2CpuReference reference(spec);
    REQUIRE(reference.valid());
    std::array<Block, 3> blocks{};
    for (std::size_t block = 0; block < blocks.size(); ++block) {
        for (std::size_t frame = 0; frame < blocks[block].input.size(); ++frame)
            blocks[block].input[frame] = std::sin(static_cast<float>(block * 64 + frame) * 0.031f);
        REQUIRE(reference.process(blocks[block].input, blocks[block].expected));
    }

    const auto submit = [&](std::uint64_t sequence, const Block& block) {
        auto write = arena.grant_write(sequence);
        REQUIRE(write);
        std::memcpy(write->bytes.data(), block.input.data(), sizeof(block.input));
        REQUIRE(arena.publish_written({write->token}));
        REQUIRE(arena.submit(write->token));
    };
    const auto collect = [&](std::uint64_t sequence, const Block& block) {
        std::optional<SharedIoArena::OutputLease> output;
        for (int attempt = 0; attempt < 400 && !output; ++attempt) {
            provider->poll();
            arena.drain_completions();
            output = arena.acquire_output(arena.preparation_epoch(), sequence);
            if (!output)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(output);
        std::array<float, 64> actual{};
        std::memcpy(actual.data(), output->bytes.data(), sizeof(actual));
        for (std::size_t frame = 0; frame < actual.size(); ++frame)
            CHECK(actual[frame] == Catch::Approx(block.expected[frame]).margin(2.0e-5));
        const auto token = output->token;
        output.reset();
        REQUIRE(arena.release_output({token}));
    };

    // Two physical slots overlap in flight, proving slot isolation and ordered
    // publication while the provider-owned history remains one causal stream.
    submit(1, blocks[0]);
    submit(2, blocks[1]);
    collect(1, blocks[0]);
    collect(2, blocks[1]);
    CHECK_FALSE(arena.submit({}));

    // A sequence gap is rejected before dispatch and does not poison the stream.
    auto skipped = arena.grant_write(4);
    REQUIRE(skipped);
    std::memcpy(skipped->bytes.data(), blocks[2].input.data(), sizeof(blocks[2].input));
    REQUIRE(arena.publish_written({skipped->token}));
    CHECK_FALSE(arena.submit(skipped->token));
    submit(3, blocks[2]);
    collect(3, blocks[2]);

    REQUIRE(provider->drain());
    const auto position = provider->read_a2_position_for_testing();
    REQUIRE(position);
    CHECK(*position == 192u);

    // The arena reprime crosses the same queue-ordered clear and resets its
    // logical epoch before a fresh stream can reuse either physical slot.
    arena.begin_retirement();
    CHECK(provider->can_resume_after_drain());
    REQUIRE(arena.reset_when_quiescent());
    REQUIRE(provider->drain());
    const auto reprime_position = provider->read_a2_position_for_testing();
    REQUIRE(reprime_position);
    CHECK(*reprime_position == 0u);

    // Queue-ordered clear plus counter seed resets both history and admission.
    REQUIRE(provider->reset_a2_history(1000));
    REQUIRE(provider->drain());
    const auto reset_position = provider->read_a2_position_for_testing();
    REQUIRE(reset_position);
    CHECK(*reset_position == 1000u);
    reference.reset();
    Block reset_block{};
    for (std::size_t frame = 0; frame < reset_block.input.size(); ++frame)
        reset_block.input[frame] = std::cos(static_cast<float>(frame) * 0.047f);
    REQUIRE(reference.process(reset_block.input, reset_block.expected));
    submit(1, reset_block);
    collect(1, reset_block);
    REQUIRE(arena.release());
}

TEST_CASE("Dawn A2 history fence failure is exercised and fails closed",
          "[gpu_audio][shared_io][a2][dawn][fault]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .fault = DawnSharedIoProvider::Fault::FailFirstA2HistoryFence,
        .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 history-fence fault unavailable: " + created.reason);
    REQUIRE(created.provider);
    auto program = created.provider->make_a2_program(spec);
    REQUIRE(program);
    SharedIoArenaProvider::SlotResources resources;
    REQUIRE(created.provider->create_slot(0, spec.block_size * sizeof(float),
                                          spec.block_size * sizeof(float), resources));
    SharedIoArenaProvider::SlotBufferHandle handle;
    REQUIRE(created.provider->acquire_slot_buffers(resources, handle));
    REQUIRE(program->prepare(*created.provider,
                             std::span<const SharedIoArenaProvider::SlotBufferHandle>(&handle, 1)));
    REQUIRE(created.provider->reset_a2_history(17));
    CHECK_FALSE(created.provider->drain());
    CHECK(created.provider->stats().a2_history_fences >= 1);
    CHECK(created.provider->stats().fault_injections >= 1);
}

TEST_CASE("Dawn A2 readback cancellation fault is exercised",
          "[gpu_audio][shared_io][a2][dawn][fault]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .fault = DawnSharedIoProvider::Fault::CancelA2ReadbackBeforeQueue,
        .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 readback fault unavailable: " + created.reason);
    REQUIRE(created.provider);
    auto program = created.provider->make_a2_program(spec);
    REQUIRE(program);
    SharedIoArena arena;
    REQUIRE(arena.prepare(*created.provider,
                          {.slots = 1,
                           .input_bytes_per_slot = spec.block_size * sizeof(float),
                           .output_bytes_per_slot = spec.block_size * sizeof(float),
                           .storage_kind = SharedIoArenaProvider::StorageKind::Staged},
                          std::move(program)));
    auto write = arena.grant_write(1);
    REQUIRE(write);
    std::fill(write->bytes.begin(), write->bytes.end(), std::byte{0});
    REQUIRE(arena.publish_written({write->token}));
    REQUIRE(arena.submit(write->token));
    (void)arena.drain_completions();
    CHECK(created.provider->stats().fault_injections >= 1);
    (void)arena.release();
}

TEST_CASE("Dawn A2 bindings retain exact physical slots and compact large indices",
          "[gpu_audio][shared_io][a2][dawn][ownership]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 provider unavailable: " + created.reason);
    REQUIRE(created.provider);
    auto* provider = created.provider.get();

    SharedIoArenaProvider::SlotResources prepared_resources;
    SharedIoArenaProvider::SlotResources unprepared_resources;
    REQUIRE(provider->create_slot(0, spec.block_size * sizeof(float),
                                  spec.block_size * sizeof(float), prepared_resources));
    REQUIRE(provider->create_slot(1, spec.block_size * sizeof(float),
                                  spec.block_size * sizeof(float), unprepared_resources));
    SharedIoArenaProvider::SlotBufferHandle prepared_handle;
    REQUIRE(provider->acquire_slot_buffers(prepared_resources, prepared_handle));
    const std::array<SharedIoArenaProvider::SlotBufferHandle, 1> prepared_handles{prepared_handle};
    auto program = provider->make_a2_program(spec);
    REQUIRE(program);
    REQUIRE(program->prepare(*provider, prepared_handles));
    REQUIRE(provider->drain());

    auto inbox = std::make_shared<SharedIoTerminalInbox>();
    REQUIRE(inbox->prepare(2));
    const SharedIoSlotLedger::SlotToken foreign_slot_token{
        .slot = 1, .preparation_epoch = 1, .stream_sequence = 1, .slot_generation = 1};
    CHECK_FALSE(program->submit(*provider, unprepared_resources, foreign_slot_token, inbox));

    SharedIoArenaProvider::SlotResources invalid_resources;
    invalid_resources.opaque = reinterpret_cast<void*>(static_cast<std::uintptr_t>(1));
    const SharedIoSlotLedger::SlotToken invalid_token{
        .slot = 0, .preparation_epoch = 1, .stream_sequence = 2, .slot_generation = 1};
    CHECK_FALSE(provider->submit_a2_program(invalid_resources, invalid_token, inbox));

    CHECK_FALSE(provider->create_slot(0, spec.block_size * sizeof(float),
                                      spec.block_size * sizeof(float), invalid_resources));
    REQUIRE(program->release());

    SharedIoArenaProvider::SlotResources large_resources;
    constexpr auto large_index = std::numeric_limits<std::uint32_t>::max();
    REQUIRE(provider->create_slot(large_index, spec.block_size * sizeof(float),
                                  spec.block_size * sizeof(float), large_resources));
    SharedIoArenaProvider::SlotBufferHandle large_handle;
    REQUIRE(provider->acquire_slot_buffers(large_resources, large_handle));
    const std::array<SharedIoArenaProvider::SlotBufferHandle, 1> large_handles{large_handle};
    auto compact_program = provider->make_a2_program(spec);
    REQUIRE(compact_program);
    REQUIRE(compact_program->prepare(*provider, large_handles));
    REQUIRE(provider->drain());
    REQUIRE(compact_program->release());
}

TEST_CASE("Dawn A2 wrappers cannot operate on a replacement model",
          "[gpu_audio][shared_io][a2][dawn][ownership]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(weights, kernels, dilations, offsets);
    auto created = DawnSharedIoProvider::create({
        .expected_dawn_revision = PULP_GPU_AUDIO_EXPECTED_DAWN_SHA,
        .storage_kind = SharedIoArenaProvider::StorageKind::Staged,
    });
    if (!created.provider)
        pulp::test::gpu_unavailable("Dawn A2 provider unavailable: " + created.reason);
    REQUIRE(created.provider);
    auto* provider = created.provider.get();

    SharedIoArenaProvider::SlotResources resources;
    REQUIRE(provider->create_slot(0, spec.block_size * sizeof(float),
                                  spec.block_size * sizeof(float), resources));
    SharedIoArenaProvider::SlotBufferHandle handle;
    REQUIRE(provider->acquire_slot_buffers(resources, handle));

    auto stale = provider->make_a2_program(spec);
    auto replacement = provider->make_a2_program(spec);
    REQUIRE(stale);
    REQUIRE(replacement);
    const std::array<SharedIoArenaProvider::SlotBufferHandle, 1> handles{handle};
    REQUIRE(stale->prepare(*provider, handles));
    REQUIRE(provider->drain());
    REQUIRE(provider->release_a2_program());

    REQUIRE(replacement->prepare(*provider, handles));
    REQUIRE(provider->drain());
    auto inbox = std::make_shared<SharedIoTerminalInbox>();
    REQUIRE(inbox->prepare(1));
    const SharedIoSlotLedger::SlotToken token{
        .slot = 0, .preparation_epoch = 1, .stream_sequence = 1, .slot_generation = 1};
    CHECK_FALSE(stale->submit(*provider, resources, token, inbox));
    CHECK_FALSE(stale->reprime_when_quiescent());
    CHECK_FALSE(stale->release());
    CHECK(provider->a2_program_generation() != 0);

    REQUIRE(replacement->reprime_when_quiescent());
    REQUIRE(provider->drain());
    REQUIRE(replacement->release());
}
