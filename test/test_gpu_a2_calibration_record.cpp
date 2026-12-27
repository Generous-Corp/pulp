// Calibration records decide whether A2 may use the GPU. Every way a record can
// be wrong must be refused with its own cause. The records here are synthetic.

#include "detail/a2_calibration_record.hpp"
#include "support/fixture_root.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>

using namespace pulp::gpu_audio::detail;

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
