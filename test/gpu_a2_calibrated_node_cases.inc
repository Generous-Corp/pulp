// The node may run A2 on the GPU only under a calibration that covers this
// build, machine and host setup. Every refusal must leave the GPU untouched and
// name its cause. The records and the facts they match are made up.
//
// Compiled into the neural model factory suite, which already includes these
// headers, so the cases add no translation unit that includes them again.

#include "detail/gpu_neural_model.hpp"
#include "detail/gpu_neural_realtime_test_access.hpp"
#include "support/thread_progress.hpp"
#include "support/uncalibrated_a2_backend.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <pulp/gpu_audio/gpu_a2.hpp>
#include <pulp/gpu_audio/gpu_audio_availability.hpp>
#include <pulp/gpu_audio/gpu_audio_transport.hpp>
#include <pulp/gpu_audio/gpu_neural_model.hpp>
#include <pulp/gpu_audio/gpu_neural_realtime_node.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace a2_calibrated_node {

using namespace pulp;
using namespace pulp::gpu_audio;
using detail::A2CalibrationRecord;
using detail::A2CalibrationTarget;
using enum GpuA2Refusal;

namespace {

constexpr std::uint32_t kBlock = 128;
constexpr std::uint32_t kLead = 2;
using Reason = GpuAudioUnavailableReason;
constexpr std::uint64_t kWarmUp = detail::kA2WarmUpBlocks;
constexpr std::uint64_t kGapNs = 1'000'000'000; // one long callback, never missed here
constexpr std::string_view kSha =
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

A2CalibrationTarget made_up_machine() {
    return {.sdk_revision = std::string(40, '1'),
            .dawn_revision = std::string(40, '2'),
            .program_sha256 = std::string(64, '3'),
            .hardware_model = "Synthetic1,1",
            .macos_build = "00A000",
            .gpu_name = "Synthetic GPU",
            .gpu_vendor_id = 4203,
            .native_authenticated = true,
            .kind = detail::A2RecordKind::Lite,
            .model_sample_rate = 48'000,
            .model_block_size = kBlock,
            .slots = 2};
}

A2CalibrationRecord made_up_record(std::uint64_t worst_us = 1'000) {
    const auto cell = [&](std::uint32_t instances) {
        return detail::A2CalibrationCell{
            .host = {.sample_rate = 44'100, .block_size = 128, .instances = instances},
            .paced_callbacks = detail::kA2MinimumPacedQuanta,
            .paced_quanta = detail::kA2MinimumPacedQuanta * instances,
            .worst_us = worst_us,
            .passed = true};
    };
    return {.target = made_up_machine(), .cells = {cell(1), cell(4)}};
}

GpuA2CalibrationResult handle(A2CalibrationRecord record) {
    return {.calibration = std::make_shared<const GpuA2Calibration>(
                std::make_shared<const A2CalibrationRecord>(std::move(record))),
            .refusal = GpuA2Refusal::None};
}

// The CPU model halves its input, so its output is easy to tell from the GPU's.
GpuNeuralCpuKernel half() {
    static int state = 0;
    return {&state, [](void*) noexcept { return true; },
            [](void*, const float* in, float* out, std::uint32_t frames) noexcept {
                std::transform(in, in + frames, out, [](float x) { return 0.5f * x; });
            },
            [](void*) noexcept {}};
}

struct Setup {
    GpuA2CalibrationResult calibration = handle(made_up_record());
    GpuA2HostSetup host{.host_sample_rate = 44'100,
                        .host_block_size = 128,
                        .instances = 1,
                        .min_callback_gap_ns = kGapNs,
                        .max_blocks_per_callback = 2};
    std::uint32_t slots = 2;
    std::uint32_t lead = kLead;
    std::uint32_t inflight = 0;
    std::function<void(A2CalibrationTarget&)> facts = [](A2CalibrationTarget& running) {
        running = made_up_machine();
    };
    bool product = false; // the public factory with its own backend
    bool uncalibrated = false;
    bool consent = false; // the public a2_allow_uncalibrated
    bool staged = false;
    const bool* lost = nullptr;
};

struct Rig {
    std::vector<float> weights = std::vector<float>(gpu_a2_weight_count(GpuA2Kind::Lite), 0.0f);
    GpuNeuralModelHandle model;
    std::unique_ptr<GpuNeuralRealtimeNode> node;
    GpuAudioTransport transport;
    std::array<float, kBlock> input{}, output{};
    std::uint32_t blocks = 0;
    std::uint32_t lead;

    explicit Rig(const Setup& setup) : lead(setup.lead) {
        const auto kernel = half();
        const GpuA2Session::Config a2{.kind = GpuA2Kind::Lite,
                                      .sample_rate = 48'000,
                                      .block_size = kBlock,
                                      .weights = weights,
                                      .slots = setup.slots};
        GpuNeuralModelRequest request;
        request.family = NeuralFamily::Custom;
        request.manifest = {.model_id = "consumer.model",
                            .architecture = "consumer",
                            .model_version = "1",
                            .artifact_id = "consumer.weights",
                            .artifact_sha256 = kSha,
                            .license = "MIT",
                            .runtime = "consumer.runtime.v1",
                            .artifact_size_bytes = 1024,
                            .sample_rate_hz = 48'000,
                            .redistributable = true};
        request.block_size = kBlock;
        request.channel_kernels = std::span(&kernel, 1);
        request.a2_gpu = &a2;
        request.a2_calibration = setup.calibration;
        request.a2_host = setup.host;
        request.a2_allow_uncalibrated = setup.consent;
        request.gpu_max_inflight = setup.inflight;
        using Storage = detail::DawnSharedIoProvider::StorageKind;
        auto result = setup.product
                          ? make_gpu_neural_model(request)
                          : test::make_test_a2_model(
                                request, {.uncalibrated = setup.uncalibrated,
                                          .facts = setup.facts,
                                          .lost = setup.lost,
                                          .storage = setup.staged ? Storage::Staged
                                                                  : Storage::ImportedHostPointer});
        REQUIRE(result);
        model = result.model;
        node = std::make_unique<GpuNeuralRealtimeNode>(
            GpuNeuralRealtimeNode::Config{.family = NeuralFamily::Custom,
                                          .model = model,
                                          .channels = 1,
                                          .lead_blocks = lead,
                                          .capacity = lead + 4,
                                          .max_inflight = setup.inflight});
        CHECK(node->a2_status().requested);
        CHECK(node->a2_status().refusal == GpuA2Refusal::NotPrepared);
        start();
    }

    void start() {
        blocks = 0;
        REQUIRE(node->prepare());
        REQUIRE(transport.prepare(node.get(), {.ring_blocks = lead + 2}));
    }

    const detail::A2StreamingBackend& backend() const {
        return dynamic_cast<const detail::A2StreamingBackend&>(*model->backend);
    }

    void process(std::uint64_t gap_ns, std::uint32_t blocks_after = 0) {
        input.fill(static_cast<float>(++blocks));
        std::array<const float*, 1> in{input.data()};
        std::array<float*, 1> out{output.data()};
        const GpuAudioCallbackTiming timing{.callback_start_ns = now_ns(),
                                            .min_callback_gap_ns = gap_ns,
                                            .blocks_after = blocks_after,
                                            .max_blocks_per_callback = blocks_after + 1};
        audio::BufferView<float> result(out.data(), 1, kBlock);
        transport.process(audio::BufferView<const float>(in.data(), 1, kBlock), result, kBlock,
                          timing);
    }

    // One callback, then pump until the GPU delivered it or gave up.
    void block(std::uint64_t gap_ns = kGapNs) {
        const auto target = transport.stats().produced_blocks + 1;
        process(gap_ns);
        (void)test::wait_for_condition(
            [&] {
                transport.pump();
                return transport.stats().produced_blocks >= target || !node->a2_status().gpu_active;
            },
            std::chrono::seconds(5));
    }

    bool cpu_played() const {
        const auto want = blocks <= lead ? 0.0f : 0.5f * static_cast<float>(blocks - lead);
        return std::all_of(output.begin(), output.end(), [&](float x) { return x == want; });
    }

    // The status and every report of the node agree that the GPU stopped, and why.
    void check_stopped(GpuA2Refusal cause, Reason reason = Reason::NotCalibrated) const {
        const auto report = node->capability_report();
        CHECK_FALSE(node->a2_status().gpu_active);
        CHECK(node->a2_status().refusal == cause);
        CHECK_FALSE(node->gpu_kernel_available());
        CHECK(node->gpu_unavailable_reason() == reason);
        CHECK_FALSE(report.gpu_kernel_available);
        CHECK(report.unavailable_reason == reason);
        CHECK(validate_gpu_audio_capability(report).accepted());
        CHECK_FALSE(transport.capability_report().gpu_kernel_available);
        CHECK(validate_gpu_audio_capability(transport.capability_report()).accepted());
    }

    // True when the GPU accepted the made-up calibration.
    bool on_gpu() const {
        if (node->a2_status().gpu_active)
            return true;
        CHECK(node->a2_status().refusal == GpuA2Refusal::ProviderUnavailable);
        if (physical_a2_required())
            FAIL("physical A2 was requested but its provider did not start");
        return false;
    }
};

void check_refused(const Setup& setup, GpuA2Refusal cause, Reason reason = Reason::NotCalibrated) {
    CAPTURE(gpu_a2_refusal_name(cause));
    Rig rig(setup);
    const auto status = rig.node->a2_status();
    CHECK(status.requested);
    CHECK_FALSE(status.gpu_active);
    CHECK(gpu_a2_refusal_name(status.refusal) == std::string_view(gpu_a2_refusal_name(cause)));
    const auto report = rig.node->capability_report();
    CHECK(report.unavailable_reason == reason);
    CHECK(validate_gpu_audio_capability(report).accepted());
    CHECK(rig.node->status_snapshot().selected_engine == GpuAudioEngine::Cpu);
    CHECK(rig.node->status_snapshot().provider_state == GpuAudioProviderState::Degraded);
    for (int i = 0; i < 4; ++i) {
        rig.block();
        CHECK(rig.cpu_played());
    }
    CHECK(rig.backend().submitted_blocks() == 0);
    CHECK(rig.node->a2_status().refusal == cause);
}

} // namespace

TEST_CASE("The public A2 path refuses every record that does not prove this build",
          "[gpu_audio][neural][a2][calibration]") {
    Setup setup;
    setup.product = true;
    setup.calibration = {};
    check_refused(setup, GpuA2Refusal::NoRecord);
    setup.calibration = read_gpu_a2_calibration({});
    check_refused(setup, GpuA2Refusal::NoRecord);
    constexpr std::string_view damaged = "{\"schema\":";
    setup.calibration = read_gpu_a2_calibration(std::as_bytes(std::span(damaged)));
    CHECK(setup.calibration.calibration == nullptr);
    check_refused(setup, GpuA2Refusal::UnreadableRecord);
    setup.calibration = {.refusal = GpuA2Refusal::SyntheticRecord};
    check_refused(setup, GpuA2Refusal::SyntheticRecord);
    // A usable record beside a refusal is still refused.
    setup.calibration = handle(made_up_record());
    setup.calibration.refusal = GpuA2Refusal::UnreadableRecord;
    check_refused(setup, GpuA2Refusal::UnreadableRecord);
    // Complete, but measured with some other SDK. No hook edits the facts here.
    setup.calibration = handle(made_up_record());
    check_refused(setup, GpuA2Refusal::WrongSdkBuild);
}

TEST_CASE("The node refuses A2 for each cause before it submits anything",
          "[gpu_audio][neural][a2][calibration]") {
    const auto facts = [](auto change) {
        Setup setup;
        setup.facts = [change](A2CalibrationTarget& running) {
            running = made_up_machine();
            change(running);
        };
        return setup;
    };
    check_refused(facts([](auto& t) { t.slots = 3; }), WrongModelOrSlots);
    // Another model also has another program. The model is the cause to show.
    check_refused(facts([](auto& t) {
                      t.kind = detail::A2RecordKind::Full;
                      t.program_sha256[0] = '4';
                  }),
                  WrongModelOrSlots);
    check_refused(facts([](auto& t) { t.sdk_revision[0] = '2'; }), WrongSdkBuild);
    check_refused(facts([](auto& t) { t.sdk_modified = true; }), WrongSdkBuild);
    check_refused(facts([](auto& t) { t.dawn_revision[0] = '3'; }), WrongDawnRevision);
    check_refused(facts([](auto& t) { t.hardware_model = "Other1,1"; }), WrongHardwareModel);
    check_refused(facts([](auto& t) { t.macos_build = "00A001"; }), WrongMacosBuild);

    const auto host = [](auto change) {
        Setup setup;
        change(setup.host);
        return setup;
    };
    check_refused(host([](auto& h) { h.host_sample_rate = 48'000; }), HostCellNotMeasured);
    check_refused(host([](auto& h) { h.host_block_size = 64; }), HostCellNotMeasured);
    check_refused(host([](auto& h) { h.instances = 0; }), HostCellNotMeasured);
    check_refused(host([](auto& h) { h.instances = 5; }), MoreInstancesThanMeasured);
    check_refused(host([](auto& h) { h.min_callback_gap_ns = 0; }), NoCallbackTiming);
    check_refused(host([](auto& h) { h.max_blocks_per_callback = 0; }), NoCallbackTiming);
    // With two blocks per callback the first one has a single gap. It needs
    // 1,000 us and the 20 % reserve.
    check_refused(host([](auto& h) { h.min_callback_gap_ns = 1'199'999; }), DeadlineTooTight);
    // Three blocks per callback need the first result within that callback.
    check_refused(host([](auto& h) { h.max_blocks_per_callback = 3; }), DeadlineTooTight);

    const auto record = [](auto change) {
        Setup setup;
        auto made_up = made_up_record();
        change(made_up);
        setup.calibration = handle(std::move(made_up));
        return setup;
    };
    // One instance is checked as four, so its own passing cell is not enough.
    check_refused(record([](auto& r) { r.cells.pop_back(); }), MoreInstancesThanMeasured);
    check_refused(record([](auto& r) { --r.cells.back().paced_quanta; }), TooFewSamples);
    check_refused(record([](auto& r) { r.cells.back().passed = false; }), FailedCell);
}

TEST_CASE("A2 reports a switched-off provider and an unrelated model",
          "[gpu_audio][neural][a2][calibration]") {
    {
        ScopedGpuAudioForce off(GpuAudioForce::Unavailable);
        if (!off.engaged())
            SKIP("the environment decides the GPU force");
        check_refused({}, ProviderDisabled, GpuAudioUnavailableReason::ForcedUnavailable);
    }
    GpuNeuralRealtimeNode empty({});
    CHECK_FALSE(empty.a2_status().requested);
    CHECK_FALSE(empty.a2_status().gpu_active);
}

TEST_CASE("Consent to an uncalibrated A2 still needs callback times",
          "[gpu_audio][neural][a2][calibration]") {
    Setup setup;
    setup.product = true;
    setup.consent = true;
    setup.calibration = {};
    setup.host.min_callback_gap_ns = 0;
    check_refused(setup, NoCallbackTiming);
    setup.host = {.host_sample_rate = 44'100, .host_block_size = 128, .instances = 1};
    check_refused(setup, NoCallbackTiming);
    // With three blocks in a callback the first is due before it can be submitted.
    setup.host.min_callback_gap_ns = kGapNs;
    setup.host.max_blocks_per_callback = 3;
    check_refused(setup, DeadlineTooTight);
}

TEST_CASE("A2 runs on an unmeasured GPU only with the caller's consent",
          "[gpu_audio][neural][a2][calibration][physical]") {
    Setup setup;
    setup.product = true;
    setup.calibration = GENERATE(0, 1) == 0 ? GpuA2CalibrationResult{} : handle(made_up_record());
    const auto cause = setup.calibration.calibration ? WrongSdkBuild : NoRecord;
    check_refused(setup, cause);
    setup.consent = true;
    Rig rig(setup);
    if (!rig.on_gpu())
        SKIP("no authenticated A2 provider");
    CHECK_FALSE(rig.node->a2_status().calibrated);
    for (std::uint32_t i = 0; i < kLead + 2; ++i)
        rig.block();
    CHECK(rig.node->a2_status().gpu_active);
    CHECK(rig.transport.delivery_snapshot().gpu_blocks > 0);
    CHECK_FALSE(rig.cpu_played());
    // The deadline still counts: one block without time ends GPU delivery.
    rig.block(1);
    rig.check_stopped(DeadlineMissed);
    for (std::uint32_t i = 0; i < kLead + 1; ++i)
        rig.block();
    CHECK(rig.cpu_played());
    CHECK(rig.transport.delivery_snapshot().silence_blocks == 0);
}

TEST_CASE("Consent keeps a record's time budget only if the record covers the GPU",
          "[gpu_audio][neural][a2][calibration][physical]") {
    Setup setup;
    setup.consent = true;
    setup.calibration = handle(made_up_record(500'000)); // needs 600 ms for each block
    const bool other_gpu = GENERATE(false, true);
    int checks = 0;
    setup.facts = [&](A2CalibrationTarget& running) {
        running = made_up_machine();
        if (++checks % 2 == 0 && other_gpu) // the second check knows the device
            running.gpu_name = "Other GPU";
    };
    Rig rig(setup);
    if (!rig.on_gpu())
        SKIP("no authenticated A2 provider");
    CHECK(checks == 2);
    CHECK(rig.node->a2_status().calibrated == !other_gpu);
    rig.block(200'000'000); // 400 ms until it is due
    CHECK(rig.node->a2_status().gpu_active == other_gpu);
}

TEST_CASE("Every A2 refusal has its own name", "[gpu_audio][a2][calibration]") {
    std::set<std::string_view> names;
    constexpr auto last = static_cast<int>(GpuA2Refusal::NoWorkerPriority);
    for (int i = 0; i <= last; ++i)
        names.insert(gpu_a2_refusal_name(static_cast<GpuA2Refusal>(i)));
    CHECK(names.size() == static_cast<std::size_t>(last) + 1);
    CHECK_FALSE(names.contains("unknown"));
    CHECK(gpu_a2_refusal_name(static_cast<GpuA2Refusal>(last + 1)) == std::string_view("unknown"));
}

TEST_CASE("A calibration does not cover a GPU provider that copies its audio",
          "[gpu_audio][neural][a2][calibration][physical]") {
    Setup staged;
    staged.staged = true;
    {
        // The same provider works, so only its memory can be the cause below.
        auto uncalibrated = staged;
        uncalibrated.uncalibrated = true;
        Rig rig(uncalibrated);
        if (!rig.on_gpu())
            SKIP("no authenticated A2 provider");
        for (int i = 0; i < 4; ++i)
            rig.block();
        REQUIRE(rig.node->a2_status().gpu_active);
        CHECK(rig.backend().submitted_blocks() == 4);
    }
    // The record and every fact match. With shared memory this setup is accepted.
    CHECK(Rig(Setup{}).node->a2_status().gpu_active);
    check_refused(staged, GpuA2Refusal::ProviderUnavailable,
                  GpuAudioUnavailableReason::DeviceInitFailed);
    staged.consent = true;
    staged.calibration = {};
    check_refused(staged, GpuA2Refusal::ProviderUnavailable,
                  GpuAudioUnavailableReason::DeviceInitFailed);
}

TEST_CASE("A2 leaves the GPU before the first block if the worker has no priority",
          "[gpu_audio][neural][a2][calibration][physical]") {
    Rig rig(Setup{});
    if (!rig.on_gpu())
        SKIP("no authenticated A2 provider");
    // What the transport's worker does before its first service.
    const auto path = detail::realtime_gpu_node_path(rig.node.get());
    REQUIRE(path.worker_priority_missing != nullptr);
    path.worker_priority_missing(path.context);
    CHECK_FALSE(rig.node->a2_status().gpu_active);
    CHECK(rig.node->a2_status().refusal == GpuA2Refusal::NoWorkerPriority);
    for (std::uint32_t i = 0; i < kLead + 3; ++i) {
        rig.block();
        CHECK(rig.cpu_played());
    }
    CHECK(rig.backend().submitted_blocks() == kWarmUp);
    CHECK(rig.transport.delivery_snapshot().gpu_blocks == 0);
    CHECK(rig.transport.delivery_snapshot().silence_blocks == 0);
    CHECK(rig.node->a2_status().refusal == GpuA2Refusal::NoWorkerPriority);
    // A later worker that has the priority, here through a new transport
    // preparation, does not bring A2 back in mid-stream. The CPU carries on, and
    // the status keeps the reason.
    REQUIRE(rig.transport.prepare(rig.node.get(), {}));
    for (std::uint32_t i = 0; i < kLead + 3; ++i) {
        rig.block();
        CHECK_FALSE(rig.node->a2_status().gpu_active);
        CHECK(rig.node->a2_status().refusal == GpuA2Refusal::NoWorkerPriority);
    }
    CHECK(rig.cpu_played());
    CHECK(rig.backend().submitted_blocks() == kWarmUp);
    CHECK(rig.transport.delivery_snapshot().gpu_blocks == 0);
    // Only a new preparation of the node starts A2 again.
    rig.start();
    REQUIRE(rig.on_gpu());
    for (std::uint32_t i = 0; i < kLead + 1; ++i)
        rig.block();
    CHECK(rig.node->a2_status().gpu_active);
    CHECK(rig.transport.delivery_snapshot().gpu_blocks == 1);
}

TEST_CASE("A calibrated A2 model runs on the GPU until a block has no time",
          "[gpu_audio][neural][a2][calibration][physical]") {
    bool lost = false;
    Rig rig(Setup{.lost = &lost});
    if (!rig.on_gpu())
        SKIP("no authenticated A2 provider");
    CHECK(rig.node->capability_report().unavailable_reason == GpuAudioUnavailableReason::None);
    // The node warms A2 up although the caller did not ask, and without deadlines.
    CHECK(rig.backend().submitted_blocks() == kWarmUp);
    for (int i = 0; i < 6; ++i)
        rig.block();
    REQUIRE(rig.node->a2_status().gpu_active);
    CHECK(rig.node->a2_status().refusal == GpuA2Refusal::None);
    CHECK(rig.backend().submitted_blocks() == kWarmUp + 6);
    CHECK(rig.transport.delivery_snapshot().gpu_blocks == 6 - kLead);

    // One block without timing, then one with too little of it.
    const std::pair<int, GpuA2Refusal> live[] = {{0, NoCallbackTiming}, {500'000, DeadlineMissed}};
    for (const auto& [gap, cause] : live) {
        CAPTURE(gap);
        const auto before = rig.backend().submitted_blocks();
        rig.block(gap);
        rig.check_stopped(cause);
        CHECK(rig.transport.capability_report().unavailable_reason == Reason::NotCalibrated);
        // Good timing does not bring the GPU back, and the CPU carries on.
        for (std::uint32_t i = 0; i < kLead + 3; ++i) {
            rig.block();
            if (i >= kLead)
                CHECK(rig.cpu_played());
        }
        CHECK(rig.backend().submitted_blocks() == before);
        CHECK(rig.node->a2_status().refusal == cause);
        CHECK(rig.transport.delivery_snapshot().silence_blocks == 0);
        // A new prepare starts again from the calibration.
        rig.start();
        REQUIRE(rig.on_gpu());
        rig.block();
        CHECK(rig.node->a2_status().gpu_active);
    }

    // The worker does not run, so a callback finds no result where one is due.
    // That callback ends GPU delivery itself, and names the cause.
    for (std::uint32_t i = 0; i < kLead + 1; ++i) {
        CHECK(rig.node->a2_status().gpu_active);
        CHECK(rig.node->status_snapshot().selected_engine == GpuAudioEngine::Gpu);
        rig.process(kGapNs);
    }
    rig.check_stopped(DeadlineMissed);
    CHECK(rig.node->status_snapshot().selected_engine == GpuAudioEngine::Cpu);
    CHECK(rig.cpu_played());
    // The worker then finds out why: the GPU is gone.
    lost = true;
    rig.transport.pump();
    rig.check_stopped(ProviderUnavailable, Reason::DeviceLost);
    CHECK(rig.transport.capability_report().unavailable_reason == Reason::DeviceLost);
    CHECK(rig.node->recovery_reason() == GpuAudioRecoveryReason::ProviderLost);
    lost = false;
    rig.start();
    REQUIRE(rig.on_gpu());

    using Access = detail::NeuralRealtimeTestAccess;
    Access::request_recovery(*rig.node, detail::SharedIoRecoveryReason::OfflineFence);
    CHECK(rig.node->a2_status().refusal == GpuA2Refusal::DeliveryStopped);
    CHECK_FALSE(rig.node->a2_status().gpu_active);
    rig.start();
    Access::request_recovery(*rig.node, detail::SharedIoRecoveryReason::ProviderFailure);
    CHECK(rig.node->a2_status().refusal == GpuA2Refusal::ProviderUnavailable);

    // A lost GPU counts at once, although two finished blocks still wait.
    rig.start();
    for (std::uint32_t i = 0; i < kLead + 1; ++i)
        rig.block();
    REQUIRE(rig.node->a2_status().gpu_active);
    rig.model->backend->revoke_provider_identity();
    REQUIRE(rig.node->recovery_reason() == GpuAudioRecoveryReason::ProviderFailure);
    CHECK_FALSE(rig.node->a2_status().gpu_active);
    CHECK(rig.node->a2_status().refusal == GpuA2Refusal::ProviderUnavailable);
    const auto played = rig.transport.delivery_snapshot().gpu_blocks;
    rig.process(kGapNs);
    CHECK(rig.transport.delivery_snapshot().gpu_blocks == played);
    CHECK(rig.cpu_played());
}

TEST_CASE("A2 has the time its lead really leaves at a steady host",
          "[gpu_audio][neural][a2][calibration][physical]") {
    // At 44.1 kHz a callback of 128 frames can run two blocks, but not each time.
    // Three blocks later is two callbacks later, although two blocks in each
    // would make it one. The slowest measured block fits only the first.
    constexpr std::uint64_t kCallbackNs = 128'000'000'000 / 44'100;
    auto record = made_up_record(3'888);
    record.target.slots = 3;
    Setup setup{.calibration = handle(record), .slots = 3, .lead = 3, .inflight = 3};
    setup.facts = [](A2CalibrationTarget& running) {
        running = made_up_machine();
        running.slots = 3;
    };
    setup.host.min_callback_gap_ns = kCallbackNs;
    // Only for a caller that promises to run each block when it is full.
    check_refused(setup, GpuA2Refusal::DeadlineTooTight);
    setup.host.steady_callback_gap_ns = kCallbackNs;
    auto shorter = setup;
    shorter.lead = 2;
    check_refused(shorter, GpuA2Refusal::DeadlineTooTight);

    Rig rig(setup);
    if (!rig.on_gpu())
        SKIP("no authenticated A2 provider");
    // Three blocks wait for the GPU at once.
    const auto before = rig.backend().submitted_blocks();
    for (int i = 0; i < 3; ++i)
        rig.process(kGapNs);
    rig.transport.pump();
    CHECK(rig.backend().submitted_blocks() == before + 3);
    // At the real gap the running node takes the first of two blocks too. A busy machine can
    // use up the time before the pump, so there are several attempts.
    bool taken = false;
    for (int attempt = 0; attempt < 50 && !taken; ++attempt) {
        rig.start();
        REQUIRE(rig.on_gpu());
        const auto prepared = rig.backend().submitted_blocks();
        rig.process(kCallbackNs, 1);
        rig.transport.pump();
        taken = rig.backend().submitted_blocks() == prepared + 1;
    }
    CHECK(taken);
}

TEST_CASE("An A2 result that comes back late is dropped and ends GPU delivery",
          "[gpu_audio][neural][a2][calibration][physical]") {
    constexpr std::uint64_t kShortGapNs = 25'000'000;
    Setup setup;
    setup.host.min_callback_gap_ns = kShortGapNs;
    Rig rig(setup);
    if (!rig.on_gpu())
        SKIP("no authenticated A2 provider");
    std::uint64_t submitted = 0;
    // On a busy machine the GPU can finish within the pump that submitted the
    // block. That result is on time, so start over.
    for (int attempt = 0; attempt < 50; ++attempt) {
        if (attempt != 0) {
            rig.start();
            REQUIRE(rig.on_gpu());
        }
        rig.process(kShortGapNs);
        rig.process(kGapNs); // in flight as well, and with ample time
        rig.transport.pump();
        submitted = rig.backend().submitted_blocks();
        REQUIRE(submitted == (attempt + 1) * (kWarmUp + 2));
        if (rig.transport.stats().produced_blocks == 0)
            break;
    }
    REQUIRE(rig.transport.stats().produced_blocks == 0);
    // Both callback gaps pass before anyone looks for the result.
    std::this_thread::sleep_for(std::chrono::nanoseconds(3 * kShortGapNs));
    REQUIRE(test::wait_for_condition(
        [&] {
            rig.transport.pump();
            return !rig.node->a2_status().gpu_active;
        },
        std::chrono::seconds(5)));
    rig.check_stopped(DeadlineMissed);
    // The callbacks that would take both results, before the worker runs again.
    rig.process(kGapNs);
    rig.process(kGapNs);
    CHECK(rig.transport.delivery_snapshot().gpu_blocks == 0);
    CHECK(rig.cpu_played());
    for (int i = 0; i < 5; ++i)
        rig.block();
    CHECK(rig.backend().submitted_blocks() == submitted);
    // The second result was on time, but the GPU had already stopped.
    CHECK(rig.transport.delivery_snapshot().gpu_blocks == 0);
    CHECK(rig.cpu_played());
}

TEST_CASE("A2 is reported on the CPU only once no queued GPU block can play",
          "[gpu_audio][neural][a2][calibration][physical]") {
    constexpr std::uint64_t kShortGapNs = 25'000'000;
    enum class Block { Untimed, TooLittleTime, Late };
    // The worker is held when it has named the cause but not yet closed
    // delivery, right after it closed it, and at the end of its pass.
    enum Step { CauseNamed, Closed, PassDone };
    const auto kind = GENERATE(Block::Untimed, Block::TooLittleTime, Block::Late);
    const auto step = GENERATE(CauseNamed, Closed, PassDone);
    CAPTURE(static_cast<int>(kind), static_cast<int>(step));
    const auto cause = kind == Block::Untimed ? NoCallbackTiming : DeadlineMissed;
    Setup setup;
    setup.host.min_callback_gap_ns = kShortGapNs;
    Rig rig(setup);
    if (!rig.on_gpu())
        SKIP("no authenticated A2 provider");
    struct Held {
        Rig& rig;
        int stop_at;
        detail::StreamingDeliveryGate gate{};
        int seen = 0;
        bool probed = false, played = false;
        GpuA2Status status{};
        void at() {
            if (seen++ != stop_at)
                return;
            probed = true;
            status = rig.node->a2_status();
            const auto before = rig.transport.delivery_snapshot().gpu_blocks;
            rig.process(kGapNs);
            played = rig.transport.delivery_snapshot().gpu_blocks != before;
        }
    } held{rig, step};
    const auto stopped = [&] {
        return rig.node->recovery_reason() != GpuAudioRecoveryReason::None;
    };
    // On a busy machine the GPU can finish a block within the pump that submits
    // it. That result is on time, so start over.
    for (int attempt = 0; attempt < 50 && !stopped(); ++attempt) {
        if (attempt != 0) {
            rig.start();
            REQUIRE(rig.on_gpu());
        }
        for (std::uint32_t i = 0; i < kLead + 2; ++i)
            rig.block();
        REQUIRE(rig.node->a2_status().gpu_active);
        held.gate = rig.model->backend->delivery_gate();
        rig.model->backend->set_delivery_gate({&held, [](void* self) noexcept {
                                                   auto& h = *static_cast<Held*>(self);
                                                   h.at();
                                                   h.gate.close(h.gate.owner);
                                                   h.at();
                                               }});
        const auto produced = rig.transport.stats().produced_blocks;
        rig.process(kind == Block::Untimed         ? 0
                    : kind == Block::TooLittleTime ? 500'000
                                                   : kShortGapNs);
        rig.transport.pump();
        if (kind == Block::Late && rig.transport.stats().produced_blocks == produced) {
            std::this_thread::sleep_for(std::chrono::nanoseconds(3 * kShortGapNs));
            REQUIRE(test::wait_for_condition(
                [&] {
                    rig.transport.pump();
                    return stopped();
                },
                std::chrono::seconds(5)));
        }
    }
    REQUIRE(stopped());
    while (!held.probed)
        held.at();
    // The first step is the control: a finished block was waiting, and it plays.
    CHECK(held.played == (step == CauseNamed));
    CHECK(held.status.gpu_active == held.played);
    CHECK(held.status.refusal == (held.played ? GpuA2Refusal::None : cause));
    rig.check_stopped(cause);
    const auto played = rig.transport.delivery_snapshot().gpu_blocks;
    for (int i = 0; i < 4; ++i)
        rig.block();
    CHECK(rig.transport.delivery_snapshot().gpu_blocks == played);
}

namespace {
// Stands still until a test arms it, then jumps after the next reading.
std::uint64_t g_now = 1'000'000'000, g_jump = 0;
bool g_armed = false;
std::uint64_t jumping_clock() noexcept {
    const auto now = g_now;
    if (std::exchange(g_armed, false))
        g_now += g_jump;
    return now;
}
} // namespace

TEST_CASE("An A2 result seen after its deadline is late even if the service began in time",
          "[gpu_audio][neural][a2][calibration][physical]") {
    const bool late = GENERATE(false, true);
    CAPTURE(late);
    const std::vector<float> weights(gpu_a2_weight_count(GpuA2Kind::Lite), 0.0f);
    const detail::StreamingModelSpec spec{.model_id = "a2",
                                          .architecture = "nam.a2",
                                          .model_version = "1",
                                          .weights_hash = kSha,
                                          .runtime_hash = "runtime",
                                          .input_channels = 1,
                                          .output_channels = 1,
                                          .sample_rate = 48'000,
                                          .block_size = kBlock};
    test::TestA2Backend backend({.session = {.kind = GpuA2Kind::Lite,
                                             .sample_rate = 48'000,
                                             .block_size = kBlock,
                                             .weights = weights,
                                             .slots = 2},
                                 .max_inflight = 2,
                                 .calibration = handle(made_up_record()),
                                 .host = Setup{}.host,
                                 .model_id = "a2",
                                 .architecture = "nam.a2",
                                 .model_version = "1",
                                 .artifact_sha256 = std::string(kSha)},
                                {.facts = Setup{}.facts, .clock = &jumping_clock});
    if (!backend.prepare({.spec = &spec,
                          .artifact_id = "a2",
                          .artifact_hash = kSha,
                          .max_frames = kBlock,
                          .lead_blocks = kLead})) {
        CHECK(backend.refusal() == GpuA2Refusal::ProviderUnavailable);
        if (physical_a2_required())
            FAIL("physical A2 was requested but its provider did not start");
        SKIP("no authenticated A2 provider");
    }
    REQUIRE(backend.begin_epoch(1, detail::StreamingResetReason::TransportRestart));
    std::array<float, kBlock> input{}, output{};
    constexpr std::uint64_t kTime = 10'000'000;
    REQUIRE(backend.enqueue({.stamp = {1, 0},
                             .input = input,
                             .output = output,
                             .input_channels = 1,
                             .output_channels = 1,
                             .frames = kBlock,
                             .input_channel_stride = kBlock,
                             .output_channel_stride = kBlock,
                             .deadline_ns = g_now + kTime}) ==
            detail::StreamingAdmission::Accepted);
    // Each nonwaiting service begins before the deadline. The one that finds the
    // result looks at the clock again after it.
    detail::StreamingTerminal terminal;
    const auto begin = g_now;
    g_jump = late ? kTime + 1 : kTime;
    REQUIRE(test::wait_for_condition(
        [&] {
            g_now = begin;
            g_armed = true;
            (void)backend.service_until(0);
            return backend.receive(terminal);
        },
        std::chrono::seconds(5)));
    using Terminal = detail::StreamingBackendTerminalDisposition;
    CHECK(terminal.disposition == (late ? Terminal::ProviderFailed : Terminal::Completed));
    CHECK(backend.refusal() == (late ? GpuA2Refusal::DeadlineMissed : GpuA2Refusal::None));
    REQUIRE(backend.release());
}

TEST_CASE("A2 does not prepare without a CPU model that plays",
          "[gpu_audio][neural][a2][calibration]") {
    Rig rig(Setup{});
    GpuNeuralRealtimeNode silent({.family = NeuralFamily::Custom,
                                  .model = rig.model,
                                  .channels = 1,
                                  .lead_blocks = kLead,
                                  .capacity = kLead + 4,
                                  .shadow_policy = GpuNeuralRealtimeNode::ShadowPolicy::None});
    CHECK_FALSE(silent.prepare());
    CHECK(silent.last_prepare_error() == GpuNeuralRealtimeNode::PrepareError::ShadowRequired);
}

TEST_CASE("The node refuses A2 on a GPU that was not measured",
          "[gpu_audio][neural][a2][calibration][physical]") {
    Setup setup;
    setup.facts = [](A2CalibrationTarget& running) {
        // Everything matches except the GPU that the device reports.
        auto changed = made_up_machine();
        changed.gpu_name = running.gpu_name;
        changed.native_authenticated = running.native_authenticated;
        running = changed;
    };
    {
        Rig rig(setup);
        CHECK_FALSE(rig.node->a2_status().gpu_active);
        CHECK(rig.backend().submitted_blocks() == 0);
        if (rig.node->a2_status().refusal == GpuA2Refusal::ProviderUnavailable) {
            if (physical_a2_required())
                FAIL("physical A2 was requested but its provider did not start");
            SKIP("no authenticated A2 provider");
        }
    }
    check_refused(setup, GpuA2Refusal::WrongGpu);
}

} // namespace a2_calibrated_node
