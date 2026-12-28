// Calibration records decide whether A2 may use the GPU. Every way a record can
// be wrong must be refused with its own cause. The records here are synthetic.

#include "detail/a2_calibration_record.hpp"
#include "detail/callback_deadline.hpp"
#include "support/fixture_root.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace pulp::gpu_audio::detail;
using pulp::gpu_audio::GpuAudioCallbackTiming;

namespace {

std::string fixture(const char* name) {
    std::ifstream file(pulp_test::fixture_root() / "test/fixtures/gpu_audio/a2_calibration" / name);
    REQUIRE(file.is_open());
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

A2CalibrationRead read(const std::string& json) {
    return read_a2_calibration(json, A2SyntheticRecords::Accept);
}

std::string replaced(std::string text, const std::string& from, const std::string& to) {
    const auto at = text.find(from);
    REQUIRE(at != std::string::npos);
    return text.replace(at, from.size(), to);
}

// The machine the synthetic record names.
A2CalibrationTarget synthetic_machine() {
    return {.sdk_revision = std::string(40, '1'),
            .dawn_revision = std::string(40, '2'),
            .program_sha256 = std::string(64, '3'),
            .hardware_model = "Synthetic1,1",
            .macos_build = "00A000",
            .gpu_name = "Synthetic GPU",
            .gpu_vendor_id = 4203,
            .native_authenticated = true,
            .kind = A2RecordKind::Lite,
            .model_sample_rate = 48000,
            .model_block_size = 128,
            .slots = 2};
}

constexpr A2HostCell kCell{.sample_rate = 48000, .block_size = 128, .instances = 1};
constexpr std::uint64_t kAmpleNs = 5'000'000;

} // namespace

TEST_CASE("A synthetic A2 record is readable only when a test asks for it",
          "[gpu_audio][a2][calibration]") {
    const auto json = fixture("synthetic-accepted.json");
    const auto product = read_a2_calibration(json);
    CHECK(product.refusal == A2Refusal::SyntheticRecord);
    CHECK(product.record == nullptr);

    const auto accepted = read(json);
    REQUIRE(accepted.refusal == A2Refusal::None);
    REQUIRE(accepted.record);
    REQUIRE(accepted.record->cells.size() == 3);
    CHECK(accepted.record->cells[0].paced_quanta == kA2MinimumPacedQuanta);
    CHECK(accepted.record->cells[0].worst_us == 1400);
    CHECK(a2_calibration_refusal(accepted.record.get(), synthetic_machine(), kCell, kAmpleNs) ==
          A2Refusal::None);
}

TEST_CASE("A damaged A2 record is refused and never repaired",
          "[gpu_audio][a2][calibration][negative]") {
    const auto json = fixture("synthetic-accepted.json");
    REQUIRE(read(json).record);
    const auto unreadable = [](const std::string& text) {
        const auto result = read(text);
        return result.refusal == A2Refusal::UnreadableRecord && result.record == nullptr;
    };

    CHECK(read("").refusal == A2Refusal::NoRecord);
    CHECK(unreadable(fixture("synthetic-refused.json")));
    CHECK(unreadable("not json"));
    CHECK(unreadable("[]"));
    CHECK(unreadable("{}"));
    CHECK(unreadable(std::string(100'000, '[')));
    CHECK(unreadable("{\"a\":" + std::string(100'000, '[')));
    CHECK(unreadable(std::string((1u << 20) + 1, ' ')));
    const auto body = json.substr(0, json.rfind('}') + 1);
    std::size_t survived = 0;
    for (std::size_t length = 1; length < body.size(); ++length)
        survived += unreadable(body.substr(0, length)) ? 0 : 1;
    CHECK(survived == 0);
    CHECK(unreadable(body + "{}"));
    CHECK(unreadable(body + std::string(1, '\0')));

    const std::pair<const char*, const char*> edits[] = {
        {"\"schema_version\": 1", "\"schema_version\": 2"},
        {"\"schema_version\": 1", "\"schema_version\": 1.0"},
        {"\"schema\": \"pulp", "\"schema\": \"other"},
        // An unknown, a missing and a repeated field.
        {"\"synthetic\": true", "\"synthetic\": true, \"extra\": 1"},
        {"\"slots\": 2", "\"slots\": 2, \"extra\": 1"},
        {"\"missed\": 0,", ""},
        {"\"missed\": 0,", "\"missed\": 0, \"missed\": 0,"},
        {"\"synthetic\": true", "\"synthetic\": \"true\""},
        {"\"revision\": \"1", "\"revision\": \"X"},
        {"\"slots\": 2", "\"slots\": 0"},
        {"\"kind\": \"lite\"", "\"kind\": \"nano\""},
        // A summary that disagrees with the samples.
        {"\"quanta\": 112500", "\"quanta\": 112501"},
        {"\"worst_us\": 1400", "\"worst_us\": 1399"},
        {"\"p95_us\": 900", "\"p95_us\": 700"},
        {"\"p99_us\": 1100", "\"p99_us\": 900"},
        // Samples out of order, empty, negative.
        {"[900, 8999]", "[600, 8999]"},
        {"[900, 8999]", "[900, 0]"},
        {"[900, 8999]", "[-900, 8999]"},
        {"[900, 8999]", "[900]"},
        // A cell that claims to pass although a quantum missed.
        {"\"missed\": 0", "\"missed\": 1"},
        {"\"late\": 0", "\"late\": 1"},
        {"\"invalid\": 0", "\"invalid\": 1"},
        // The same cell twice.
        {"\"instances\": 4", "\"instances\": 1"},
    };
    for (const auto& [from, to] : edits) {
        CAPTURE(from, to);
        CHECK(unreadable(replaced(json, from, to)));
    }
}

TEST_CASE("An A2 record from another build, machine or model is refused with its cause",
          "[gpu_audio][a2][calibration][negative]") {
    const auto result = read(fixture("synthetic-accepted.json"));
    REQUIRE(result.record);
    const auto* record = result.record.get();
    const auto refusal = [&](auto&& change) {
        auto running = synthetic_machine();
        change(running);
        return a2_calibration_refusal(record, running, kCell, kAmpleNs);
    };
    using Target = A2CalibrationTarget;
    CHECK(a2_calibration_refusal(nullptr, synthetic_machine(), kCell, kAmpleNs) ==
          A2Refusal::NoRecord);
    CHECK(refusal([](Target& t) { t.sdk_revision[0] = '2'; }) == A2Refusal::WrongSdkBuild);
    CHECK(refusal([](Target& t) { t.sdk_revision.clear(); }) == A2Refusal::WrongSdkBuild);
    CHECK(refusal([](Target& t) { t.sdk_modified = true; }) == A2Refusal::WrongSdkBuild);
    CHECK(refusal([](Target& t) { t.program_sha256[0] = '4'; }) == A2Refusal::WrongSdkBuild);
    CHECK(refusal([](Target& t) { t.dawn_revision[0] = '3'; }) == A2Refusal::WrongDawnRevision);
    // An unknown Dawn matches nothing, not even a record that has the same value.
    for (const auto& unknown : {std::string(), std::string(40, '0'), std::string(39, '2'),
                                std::string(41, '2'), std::string(40, 'G')}) {
        CAPTURE(unknown);
        auto same = *record;
        auto running = synthetic_machine();
        same.target.dawn_revision = running.dawn_revision = unknown;
        CHECK(a2_calibration_refusal(&same, running, kCell, kAmpleNs) ==
              A2Refusal::WrongDawnRevision);
    }
    CHECK(refusal([](Target& t) { t.hardware_model = "Synthetic1,2"; }) ==
          A2Refusal::WrongHardwareModel);
    CHECK(refusal([](Target& t) { t.macos_build = "00A001"; }) == A2Refusal::WrongMacosBuild);
    CHECK(refusal([](Target& t) { t.macos_build.clear(); }) == A2Refusal::WrongMacosBuild);
    CHECK(refusal([](Target& t) { t.gpu_name = "Another GPU"; }) == A2Refusal::WrongGpu);
    CHECK(refusal([](Target& t) { t.gpu_vendor_id = 1; }) == A2Refusal::WrongGpu);
    CHECK(refusal([](Target& t) { t.gpu_device_id = 7; }) == A2Refusal::WrongGpu);
    CHECK(refusal([](Target& t) { t.native_device_id = 7; }) == A2Refusal::WrongGpu);
    CHECK(refusal([](Target& t) { t.native_authenticated = false; }) == A2Refusal::WrongGpu);
    CHECK(refusal([](Target& t) { t.kind = A2RecordKind::Full; }) == A2Refusal::WrongModelOrSlots);
    CHECK(refusal([](Target& t) { t.slots = 3; }) == A2Refusal::WrongModelOrSlots);
    CHECK(refusal([](Target& t) { t.model_block_size = 64; }) == A2Refusal::WrongModelOrSlots);
    CHECK(refusal([](Target& t) { t.model_sample_rate = 44100; }) == A2Refusal::WrongModelOrSlots);
    // The record and the machine agree with each other, but in both the native
    // runtime does not confirm what the adapter reports.
    const auto device_ids = [](const char* adapter, const char* native, std::uint64_t adapter_id,
                               std::uint64_t native_id) {
        const auto changed = read(
            replaced(replaced(fixture("synthetic-accepted.json"), "\"device_id\": 0",
                              std::string("\"device_id\": ") + adapter),
                     "\"native_device_id\": 0", std::string("\"native_device_id\": ") + native));
        REQUIRE(changed.record);
        auto running = synthetic_machine();
        running.gpu_device_id = adapter_id;
        running.native_device_id = native_id;
        return a2_calibration_refusal(changed.record.get(), running, kCell, kAmpleNs);
    };
    CHECK(device_ids("7", "0", 7, 0) == A2Refusal::WrongGpu);
    CHECK(device_ids("0", "7", 0, 7) == A2Refusal::WrongGpu);
    CHECK(device_ids("7", "8", 7, 8) == A2Refusal::WrongGpu);
    CHECK(device_ids("7", "7", 7, 7) == A2Refusal::None);
    // With several things wrong, the first cause in the enum is reported.
    CHECK(refusal([](Target& t) {
              t.gpu_name = "Another GPU";
              t.macos_build = "00A001";
          }) == A2Refusal::WrongMacosBuild);

    // Measured on a modified tree: never eligible, whatever is running.
    const auto modified = read(
        replaced(fixture("synthetic-accepted.json"), "\"modified\": false", "\"modified\": true"));
    REQUIRE(modified.record);
    CHECK(a2_calibration_refusal(modified.record.get(), synthetic_machine(), kCell, kAmpleNs) ==
          A2Refusal::WrongSdkBuild);
}

TEST_CASE("An A2 host cell needs enough passing evidence and enough time",
          "[gpu_audio][a2][calibration][negative]") {
    const auto json = fixture("synthetic-accepted.json");
    const auto result = read(json);
    REQUIRE(result.record);
    const auto refusal = [&](A2HostCell cell, std::uint64_t time_ns = kAmpleNs) {
        return a2_calibration_refusal(result.record.get(), synthetic_machine(), cell, time_ns);
    };
    CHECK(refusal({48000, 64, 1}) == A2Refusal::HostCellNotMeasured);
    CHECK(refusal({96000, 128, 1}) == A2Refusal::HostCellNotMeasured);
    CHECK(refusal({48000, 128, 0}) == A2Refusal::HostCellNotMeasured);
    CHECK(refusal({48000, 128, 5}) == A2Refusal::MoreInstancesThanMeasured);
    CHECK(refusal({44100, 64, 2}) == A2Refusal::MoreInstancesThanMeasured);

    // The slowest quantum took 1,400 us; with 20 % kept free it needs 1,680 us.
    CHECK(refusal(kCell, 1'680'000) == A2Refusal::None);
    CHECK(refusal(kCell, 1'679'999) == A2Refusal::DeadlineTooTight);
    CHECK(refusal(kCell, 0) == A2Refusal::NoCallbackTiming);
    // Two instances use the four-instance measurement: 2,100 us needs 2,520 us.
    CHECK(refusal({48000, 128, 2}, 2'520'000) == A2Refusal::None);
    CHECK(refusal({48000, 128, 2}, 2'519'999) == A2Refusal::DeadlineTooTight);

    // Four instances in two buffer sizes, and one instance in one of them.
    const auto cell = [&](std::uint32_t block, std::uint32_t instances, std::uint64_t worst_us) {
        return A2CalibrationCell{.host = {48000, block, instances},
                                 .paced_callbacks = kA2MinimumPacedQuanta,
                                 .paced_quanta = kA2MinimumPacedQuanta * instances,
                                 .worst_us = worst_us,
                                 .passed = true};
    };
    const auto with = [&](auto change, A2HostCell host = {48000, 64, 4},
                          std::uint64_t time_ns = kAmpleNs) {
        auto record = *result.record;
        record.cells = {cell(128, 4, 2'000), cell(64, 4, 2'000), cell(128, 1, 3'000)};
        change(record.cells);
        return a2_calibration_refusal(&record, synthetic_machine(), host, time_ns);
    };
    using Cells = std::vector<A2CalibrationCell>;
    const auto as_is = [](Cells&) {};
    for (std::uint32_t count = 1; count <= 5; ++count)
        CHECK(with(as_is, {48000, 64, count}) ==
              (count <= 4 ? A2Refusal::None : A2Refusal::MoreInstancesThanMeasured));
    // The slower single instance counts at its whole rate: 3,000 us and 20 %.
    CHECK(with(as_is, {48000, 64, 4}, 3'600'000) == A2Refusal::None);
    CHECK(with(as_is, {48000, 64, 4}, 3'599'999) == A2Refusal::DeadlineTooTight);
    CHECK(with([](Cells& c) { c.pop_back(); }) == A2Refusal::HostCellNotMeasured);
    CHECK(with([](Cells& c) { c[2].host.sample_rate = 44100; }) == A2Refusal::HostCellNotMeasured);
    CHECK(with([](Cells& c) { c[2].passed = false; }) == A2Refusal::FailedCell);
    CHECK(with([](Cells& c) { --c[2].paced_quanta; }) == A2Refusal::TooFewSamples);
    CHECK(with([](Cells& c) { c[1].passed = false; }) == A2Refusal::FailedCell);
    // Four instances that failed in another buffer size say nothing about this
    // one. Any count that failed in this one does.
    CHECK(with([](Cells& c) { c[0].passed = false; }) == A2Refusal::None);
    CHECK(with([&](Cells& c) {
              c.push_back(cell(64, 8, 2'000));
              c.back().passed = false;
          }) == A2Refusal::FailedCell);

    const auto edited = [&](const std::string& text) {
        const auto changed = read(text);
        REQUIRE(changed.record);
        return a2_calibration_refusal(changed.record.get(), synthetic_machine(), kCell, kAmpleNs);
    };
    CHECK(edited(replaced(json, "\"passed\": true", "\"passed\": false")) == A2Refusal::FailedCell);
    CHECK(edited(replaced(json, "\"paced_callbacks\": 112501", "\"paced_callbacks\": 9999")) ==
          A2Refusal::TooFewSamples);
    // One quantum short, with a summary that agrees.
    CHECK(edited(replaced(replaced(json, "[700, 101250]", "[700, 101249]"), "\"quanta\": 112500",
                          "\"quanta\": 112499")) == A2Refusal::TooFewSamples);
}

TEST_CASE("A block's time at a steady host is the least the schedule leaves",
          "[gpu_audio][a2][calibration][deadline]") {
    // Every host cell, played callback by callback from many starting points, as
    // a resampler or a reset leaves them. Each block's time is counted, not
    // computed, and must never be less than the deadline promises. Once the
    // callbacks come evenly, and once at any distance above the shortest one.
    constexpr std::uint64_t kModelRate = 48'000, kModelBlock = 128, kSecondNs = 1'000'000'000;
    std::minstd_rand random(1);
    for (const std::uint64_t rate : {44'100, 48'000, 96'000})
        for (const std::uint64_t frames : {32, 64, 128, 512})
            for (const std::uint32_t lead : {1u, 2u, 3u, 4u}) {
                const auto period = frames * kSecondNs / rate;
                // The shortest distance: even, nearly even, and very uneven.
                for (const auto shortest : {period, period * 9 / 10, period / 4}) {
                    CAPTURE(rate, frames, lead, shortest);
                    const auto host = steady_host(static_cast<std::uint32_t>(rate),
                                                  static_cast<std::uint32_t>(frames), kModelRate,
                                                  kModelBlock, lead, shortest);
                    auto least = UINT64_MAX, promised_least = UINT64_MAX;
                    bool kept = true;
                    const auto needed = rate * kModelBlock, brought = frames * kModelRate;
                    for (std::uint64_t phase = 0; phase < needed; phase += needed / 97) {
                        // Each block's callback start, and the blocks after it there.
                        std::vector<std::pair<std::uint64_t, std::uint32_t>> blocks;
                        auto gap = UINT64_MAX; // of callbacks that ran blocks
                        std::uint32_t most = 0;
                        std::uint64_t now = 7;
                        for (std::uint64_t c = 0, have = phase; c < 400; ++c) {
                            have += brought;
                            const auto count = static_cast<std::uint32_t>(have / needed);
                            have %= needed;
                            most = std::max(most, count);
                            if (count != 0 && !blocks.empty())
                                gap = std::min(gap, now - blocks.back().first);
                            for (auto left = count; left != 0; --left)
                                blocks.emplace_back(now, left - 1);
                            // Many shortest distances in a row, then a long one.
                            now += shortest;
                            if (shortest != period && random() % 8 == 0)
                                now += random() % (3 * period);
                        }
                        for (std::size_t b = 0; b + lead < blocks.size(); ++b) {
                            const auto [ran, after] = blocks[b];
                            const auto due = delivery_deadline_ns({.callback_start_ns = ran,
                                                                   .min_callback_gap_ns = gap,
                                                                   .blocks_after = after,
                                                                   .max_blocks_per_callback = most},
                                                                  lead, ran, host);
                            const auto time = blocks[b + lead].first - ran;
                            least = std::min(least, time);
                            promised_least = std::min(promised_least, due - ran);
                            kept = kept && due - ran <= time;
                        }
                    }
                    CHECK(kept);
                    // Not too careful either, for the caller that is even.
                    if (shortest == period)
                        CHECK(promised_least == least);
                    const auto admitted =
                        least_delivery_time_ns(host.gap_ns, host.most_blocks, lead, host);
                    // One nanosecond stands for no time.
                    CHECK(admitted <= std::max<std::uint64_t>(least, 1));
                    if (shortest == period)
                        CHECK(admitted == std::max<std::uint64_t>(least, 1));
                }
            }
    // In microseconds, for the nine measured cells and the product's lead.
    const auto least = [](std::uint32_t rate, std::uint32_t frames) {
        const auto host =
            steady_host(rate, frames, 48'000, 128, 3, std::uint64_t{frames} * kSecondNs / rate);
        return least_delivery_time_ns(host.gap_ns, host.most_blocks, 3, host) / 1'000;
    };
    for (const auto frames : {32, 64, 128})
        for (const auto rate : {48'000, 96'000})
            CHECK(least(rate, frames) == 7'999);
    CHECK(least(44'100, 128) == 5'804);
    CHECK(least(44'100, 64) == 7'256);
    CHECK(least(44'100, 32) == 7'981);
}

TEST_CASE("Callbacks without a block can come close together",
          "[gpu_audio][a2][calibration][deadline]") {
    // 44.1 kHz with 32 frames runs its first blocks in callbacks 3, 7, 11 and 14.
    // Those start 2 ms apart and the empty ones run between them, 0.5 ms apart. So
    // the first result is due after 6 ms, although 11 even callbacks take 8 ms.
    const GpuAudioCallbackTiming timing{.callback_start_ns = 1, .min_callback_gap_ns = 2'000'000};
    const auto host = steady_host(44'100, 32, 48'000, 128, 3, 500'000);
    CHECK(delivery_deadline_ns(timing, 3, 1, host) == 1 + 6'000'000);
    CHECK(least_delivery_time_ns(2'000'000, 1, 3, host) == 6'000'000);
    // An even host has 3 periods between two blocks. This timing is shorter, so it
    // does not keep that promise either.
    const auto even = steady_host(44'100, 32, 48'000, 128, 3, 725'623);
    CHECK(even.time_ns > 7'900'000);
    CHECK(delivery_deadline_ns(timing, 3, 1, even) == 1 + 6'000'000);
}

TEST_CASE("A block gets no more time than its own timing allows",
          "[gpu_audio][a2][calibration][deadline]") {
    constexpr std::uint64_t kPeriod = 2'902'494;
    const auto host = steady_host(44'100, 128, 48'000, 128, 3, kPeriod);
    const auto time = [&](std::uint64_t gap, std::uint32_t after, std::uint32_t most) {
        return delivery_deadline_ns({.callback_start_ns = 1,
                                     .min_callback_gap_ns = gap,
                                     .blocks_after = after,
                                     .max_blocks_per_callback = most},
                                    3, 1, host);
    };
    REQUIRE(host.gap_ns == kPeriod);
    CHECK(time(kPeriod, 1, 2) == 1 + 2 * kPeriod);
    CHECK(time(kPeriod - 1, 1, 2) == kPeriod);
    CHECK(time(0, 1, 2) == 0);
    // More blocks in one callback than this host can bring, in this one or in a
    // later one: its schedule is void.
    for (const std::uint32_t after : {0, 1, 2})
        CHECK(time(kPeriod, after, 3) == 1 + kPeriod);
    CHECK(time(kPeriod, 3, 4) == 1);
    CHECK(time(UINT64_MAX, 1, 2) == 0);
    // A stated gap above the period counts as the period.
    CHECK(steady_host(44'100, 128, 48'000, 128, 3, UINT64_MAX).time_ns == 2 * kPeriod);
    // Numbers that are missing or too large give no schedule instead of a wrong one.
    CHECK(steady_host(44'100, 128, 48'000, 128, 3, 0).time_ns == 0);
    CHECK(steady_host(0, 128, 48'000, 128, 3, kPeriod).time_ns == 0);
    CHECK(steady_host(44'100, 0, 48'000, 128, 3, kPeriod).time_ns == 0);
    CHECK(steady_host(44'100, 128, 0, 128, 3, kPeriod).time_ns == 0);
    CHECK(steady_host(44'100, 128, 48'000, 0, 3, kPeriod).time_ns == 0);
    CHECK(steady_host(44'100, 128, 48'000, 128, 0, kPeriod).time_ns == 0);
    for (const auto huge : {UINT32_MAX, 1u << 31}) {
        CHECK(steady_host(huge, huge, huge, huge, huge, kPeriod).time_ns == 0);
        CHECK(steady_host(huge, 1, 1, huge, huge, kPeriod).time_ns == 0);
    }
}

TEST_CASE("A block of a caller that catches up has only the time of its own timing",
          "[gpu_audio][a2][calibration][deadline]") {
    // At 44.1 kHz with 128 frames the caller holds a full block back, for example
    // after a reset or a refill of its resampler, and then runs two blocks in each
    // of two callbacks in a row. No callback runs more than two. The first of the
    // four is due in the next callback, which is half the time of a steady host.
    const auto steady = steady_host(44'100, 128, 48'000, 128, 3, 2'902'494);
    for (const std::uint32_t held : {0u, 5u}) {
        std::vector<std::pair<std::uint64_t, std::uint32_t>> blocks; // callback, left there
        for (std::uint64_t c = 0; c < held; ++c)
            blocks.emplace_back(c, 0);
        for (const std::uint64_t c : {held + 1u, held + 2u})
            for (const std::uint32_t left : {1u, 0u})
                blocks.emplace_back(c, left);
        bool steady_is_too_long = false;
        for (std::size_t b = 0; b + 3 < blocks.size(); ++b) {
            CAPTURE(held, b);
            const auto time = (blocks[b + 3].first - blocks[b].first) * steady.gap_ns;
            const GpuAudioCallbackTiming timing{.callback_start_ns = 1,
                                                .min_callback_gap_ns = steady.gap_ns,
                                                .blocks_after = blocks[b].second,
                                                .max_blocks_per_callback = 2};
            CHECK(delivery_deadline_ns(timing, 3, 1) - 1 <= time);
            CHECK(least_delivery_time_ns(steady.gap_ns, 2, 3) <= time);
            steady_is_too_long |= delivery_deadline_ns(timing, 3, 1, steady) - 1 > time;
        }
        CHECK(steady_is_too_long);
    }
}
