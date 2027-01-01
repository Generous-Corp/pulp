// The A2 calibration run, driven by a fake engine on a fake clock. Nothing here
// measures a GPU, and no record written here is eligible in the product.

#include "support/a2_calibration_fixture.hpp"
#include "support/a2_calibration_run.hpp"

#include <catch2/catch_test_macros.hpp>
#include <choc/text/choc_JSON.h>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <random>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <pthread.h>
#endif

using namespace pulp::test::a2;
using namespace pulp::gpu_audio::detail;

namespace {

class FakeClock final : public Clock {
  public:
    std::uint64_t now_ns() override {
        return now_;
    }
    void pause() override {
        now_ += ++pauses_ == stall_on_pause ? 20'000'000 : 20'000;
    }
    // This pause lasts 20 ms: the host thread did not run.
    std::uint64_t stall_on_pause = 0;

  private:
    std::uint64_t pauses_ = 0;
    std::uint64_t now_ = 1'000'000'000;
};

// A causal model: each sample depends on the one before it.
class FakeModel final : public Reference {
  public:
    void process(std::span<const float> input, std::span<float> output) override {
        for (std::size_t i = 0; i < input.size(); ++i) {
            output[i] = 0.5f * input[i] + 0.25f * previous_;
            previous_ = input[i];
        }
    }

  private:
    float previous_ = 0.0f;
};

struct Faults {
    static constexpr auto kNever = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t slow = kNever, wrong = kNever, not_a_number = kNever, lost = kNever;
    std::uint64_t failed = kNever, refused = kNever, skipped = kNever, moved = kNever;
};

class FakeEngine final : public Engine {
  public:
    explicit FakeEngine(FakeClock& clock, Faults faults = {}, std::uint64_t latency_ns = 700'000)
        : clock_(clock), faults_(faults), latency_ns_(latency_ns) {}

    EngineFacts facts() const override {
        return facts_;
    }
    bool submit(std::span<const float> input, std::uint64_t sequence,
                std::uint64_t deadline_ns) override {
        if (sequence == faults_.refused || work_.size() >= slots)
            return false;
        if (sequence == faults_.moved)
            facts_.registry_id = "another";
        deadlines.push_back(deadline_ns);
        Work work{.sequence = sequence, .ready_ns = clock_.now_ns() + latency_ns_};
        work.output.resize(input.size());
        model_.process(input, work.output);
        if (sequence == faults_.slow)
            work.ready_ns += 50'000'000;
        if (sequence == faults_.wrong)
            work.output[64] += 0.01f;
        if (sequence == faults_.not_a_number)
            work.output[64] = std::numeric_limits<float>::quiet_NaN();
        if (sequence == faults_.lost)
            work.ready_ns = Faults::kNever;
        if (!recorded_us.empty() && sequence >= recorded_from) {
            const auto index = sequence - recorded_from;
            work.ready_ns = index < recorded_us.size()
                                ? clock_.now_ns() + recorded_us[index] * 1'000
                                : Faults::kNever;
        }
        if (sequence != faults_.skipped)
            work_.push_back(std::move(work));
        return true;
    }
    void service(std::uint64_t now_ns) override {
        serviced_ns_ = now_ns;
    }
    std::optional<Delivery> receive(std::span<float> output) override {
        if (work_.empty() || work_.front().ready_ns > serviced_ns_)
            return std::nullopt;
        auto work = std::move(work_.front());
        work_.pop_front();
        std::copy(work.output.begin(), work.output.end(), output.begin());
        return Delivery{work.sequence, work.sequence != faults_.failed};
    }

    std::vector<std::uint64_t> deadlines;
    std::size_t slots = std::numeric_limits<std::size_t>::max();
    // Times of a real run, from this quantum on. After them nothing returns.
    std::uint64_t recorded_from = 0;
    std::vector<std::uint64_t> recorded_us;
    EngineFacts facts_{.target = {.sdk_revision = std::string(40, 'a'),
                                  .dawn_revision = std::string(40, 'b'),
                                  .program_sha256 = std::string(64, 'c'),
                                  .hardware_model = "Fake1,1",
                                  .macos_build = "00A000",
                                  .gpu_name = "Fake GPU",
                                  .gpu_vendor_id = 1,
                                  .native_authenticated = true,
                                  .model_sample_rate = kModelRate,
                                  .model_block_size = kQuantumFrames,
                                  .slots = 2},
                       .registry_id = "fake"};

  private:
    struct Work {
        std::uint64_t sequence = 0;
        std::uint64_t ready_ns = 0;
        std::vector<float> output;
    };
    FakeClock& clock_;
    Faults faults_;
    std::uint64_t latency_ns_;
    std::uint64_t serviced_ns_ = 0;
    FakeModel model_;
    std::deque<Work> work_;
};

struct Rig {
    FakeClock clock;
    std::vector<std::unique_ptr<FakeEngine>> engines;
    std::vector<std::unique_ptr<FakeModel>> models;
    std::vector<Stream> streams;

    void add(Faults faults = {}, std::uint64_t latency_ns = 700'000) {
        engines.push_back(std::make_unique<FakeEngine>(clock, faults, latency_ns));
        models.push_back(std::make_unique<FakeModel>());
        streams.push_back({engines.back().get(), models.back().get()});
    }
    CellResult run(CellPlan plan) {
        return run_paced_cell(plan, streams, clock);
    }
};

constexpr CellPlan kShort{.warmup_quanta = 8, .measured_quanta = 64};

} // namespace

#if defined(__APPLE__)
TEST_CASE("The calibration thread runs at the priority of a plug-in's GPU worker",
          "[gpu_audio][a2][calibration][run]") {
    bool set = false;
    qos_class_t before{}, after{};
    std::thread([&] {
        (void)pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
        before = qos_class_self();
        set = use_worker_priority();
        after = qos_class_self();
    }).join();
    CHECK(before == QOS_CLASS_UTILITY);
    CHECK(set);
    CHECK(after == QOS_CLASS_USER_INTERACTIVE);
}
#endif

TEST_CASE("A paced A2 cell keeps the host's rate and shares a callback's deadline",
          "[gpu_audio][a2][calibration][run]") {
    SECTION("one quantum per callback") {
        Rig rig;
        rig.add();
        const auto result = rig.run(kShort);
        CHECK(result->passed());
        CHECK(result->quanta() == 64);
        CHECK(result->callbacks == 64);
        const auto& due = rig.engines[0]->deadlines;
        REQUIRE(due.size() == 72);
        // 48,000 / 128 callbacks a second: 375 of them take one second.
        CHECK(due[1] - due[0] >= 2'666'666);
        CHECK(due[1] - due[0] <= 2'666'667);
        CHECK(result->percentile_us(99) >= 700);
        CHECK(result->percentile_us(99) <= 740);
    }
    SECTION("two quanta per callback are due together, at the next callback") {
        Rig rig;
        rig.add();
        const auto result =
            rig.run({.host_block_size = 256, .warmup_quanta = 0, .measured_quanta = 64});
        CHECK(result->passed());
        CHECK(result->callbacks == 32);
        const auto& due = rig.engines[0]->deadlines;
        REQUIRE(due.size() == 64);
        CHECK(due[0] == due[1]);
        CHECK(due[2] == due[3]);
        CHECK(due[2] > due[1]);
    }
    SECTION("a result due in its own callback is late") {
        Rig rig;
        rig.add();
        const auto result =
            rig.run({.host_block_size = 512, .warmup_quanta = 0, .measured_quanta = 64});
        CHECK(result->late == 32);
        CHECK_FALSE(result->passed());
    }
    SECTION("a result due when its own callback starts is late even at zero latency") {
        // 3.75 quanta per callback, so 30 of 64 are due in the callback that
        // submits them. The fake clock has not moved when they come back.
        Rig rig;
        rig.add({}, 0);
        const auto result =
            rig.run({.host_block_size = 480, .warmup_quanta = 0, .measured_quanta = 64});
        CHECK(result->quanta() == 64);
        CHECK(result->late == 30);
        CHECK_FALSE(result->passed());
    }
    SECTION("a result is late by the clock even when the host was late too") {
        // The engine needs 0.7 ms, but the host sleeps through the callbacks that
        // take the results. All of them are there when those callbacks run at
        // last, so a plugin would play them.
        Rig rig;
        rig.add();
        rig.clock.stall_on_pause = 2'000;
        const auto result = rig.run(kShort);
        CHECK(result->missed == 0);
        CHECK(result->invalid == 0);
        CHECK(result->late > 0);
        CHECK_FALSE(result->passed());
    }
    SECTION("other host rates supply 375 quanta a second") {
        for (const auto rate : {44'100u, 48'000u, 96'000u}) {
            for (const auto block : {32u, 64u, 128u}) {
                CAPTURE(rate, block);
                const CellPlan plan{.host_sample_rate = rate, .host_block_size = block};
                const auto hour = std::uint64_t{rate} * 3600 / block;
                CHECK(callback_start_ns(plan, hour) <= 3'600'000'000'000ull);
                CHECK(callback_start_ns(plan, hour) > 3'599'990'000'000ull);
                CHECK(quanta_through(plan, hour) >= 375u * 3600);
                CHECK(quanta_through(plan, hour) <= 375u * 3600 + 1);
            }
        }
    }
}

TEST_CASE("One bad quantum fails an A2 cell", "[gpu_audio][a2][calibration][run][negative]") {
    const auto run = [](Faults faults) {
        Rig rig;
        rig.add(faults);
        return rig.run(kShort);
    };
    CHECK(run({})->passed());

    const auto slow = run({.slow = 40});
    CHECK(slow->late > 0);
    CHECK_FALSE(slow->passed());
    // The slow result stays in the evidence.
    CHECK(slow->delivery_us.rbegin()->first > 50'000);

    CHECK(run({.wrong = 40})->invalid == 1);
    CHECK_FALSE(run({.wrong = 40})->passed());
    CHECK(run({.not_a_number = 40})->invalid == 1);
    CHECK(run({.failed = 40})->missed == 1);
    CHECK_FALSE(run({.failed = 40})->passed());
    CHECK(run({.lost = 40})->missed > 0);
    CHECK(run({.refused = 40})->refused);
    CHECK(run({.refused = 40})->missed == 1);
    CHECK(run({.refused = 40})->error.empty());
    CHECK_FALSE(run({.refused = 40})->passed());
    CHECK_FALSE(run({.skipped = 40})->error.empty());
    CHECK_FALSE(run({.moved = 40})->error.empty());
    CHECK_FALSE(run({.moved = 40})->passed());
    // Warm-up may be slow, never wrong.
    const auto cold = run({.wrong = 2});
    CHECK(cold->invalid == 1);
    CHECK_FALSE(cold->passed());
}

TEST_CASE("A failing A2 cell keeps the times of the blocks that led to it",
          "[gpu_audio][a2][calibration][run]") {
    // Long enough that the ring wraps before the failure and would wrap again
    // after it.
    constexpr CellPlan plan{.warmup_quanta = 40, .measured_quanta = 400};
    const auto run = [&](Faults faults) {
        Rig rig;
        rig.add();
        rig.add(faults);
        return rig.run(plan);
    };
    const auto find = [](const CellResult& cell, std::uint32_t stream, std::uint64_t sequence) {
        const auto& blocks = cell->failure_blocks;
        const auto found = std::ranges::find_if(blocks, [&](const BlockTimes& block) {
            return block.stream == stream && block.sequence == sequence;
        });
        return found == blocks.end() ? std::nullopt : std::optional(*found);
    };
    CHECK(run({})->failure_blocks.empty());
    // The slow warm-up block is no failure, so it does not end the recording.
    const auto refused = run({.slow = 2, .refused = 100});
    REQUIRE(refused->failure_blocks.size() == kBlockTimes);
    const auto& last = refused->failure_blocks.back();
    CHECK(last.stream == 1);
    CHECK(last.sequence == 100);
    CHECK_FALSE(last.returned_ns);
    CHECK(last.callback_scheduled_ns == static_cast<std::int64_t>(callback_start_ns(plan, 100)));
    CHECK(last.callback_started_ns >= last.callback_scheduled_ns);
    CHECK(last.submitted_ns >= last.callback_started_ns);
    CHECK_FALSE(refused->unexpected);
    CHECK(last.due_ns > last.submitted_ns);
    const auto before = find(refused, 1, 98);
    REQUIRE(before);
    REQUIRE(before->returned_ns);
    // The engine answers after 0.7 ms and the clock steps by 0.02 ms.
    CHECK(*before->returned_ns - before->submitted_ns >= 700'000);
    CHECK(*before->returned_ns - before->submitted_ns <= 740'000);

    // The run goes on for 300 blocks after a slow one, which must stay.
    const auto slow = run({.slow = 100});
    const auto late = find(slow, 1, 100);
    REQUIRE(late);
    REQUIRE(late->returned_ns);
    CHECK(*late->returned_ns > late->due_ns);
    CHECK(*late->returned_ns - late->submitted_ns >= 50'000'000);

    // Block 100 never comes, so 101 ends the cell. The report shows both.
    const auto skipped = run({.skipped = 100});
    CHECK(skipped->invalid == 1);
    CHECK_FALSE(skipped->passed());
    REQUIRE(skipped->unexpected);
    CHECK(skipped->unexpected->stream == 1);
    CHECK(skipped->unexpected->sequence == 101);
    CHECK(skipped->unexpected->expected == 100);
    REQUIRE(find(skipped, 1, 100));
    CHECK_FALSE(find(skipped, 1, 100)->returned_ns);
    REQUIRE(find(skipped, 1, 101));
    CHECK(find(skipped, 1, 101)->returned_ns == skipped->unexpected->returned_ns);
    CHECK(skipped->unexpected->returned_ns > find(skipped, 1, 101)->submitted_ns);

    // The host thread sleeps for 20 ms, so a callback starts late.
    Rig host;
    host.add();
    host.clock.stall_on_pause = 2'000;
    const auto stalled = host.run(kShort);
    CHECK(std::ranges::any_of(stalled->failure_blocks, [](const BlockTimes& block) {
        return block.callback_started_ns - block.callback_scheduled_ns > 10'000'000;
    }));

    const auto lost = run({.lost = 100});
    const auto never = find(lost, 1, 100);
    REQUIRE(never);
    CHECK_FALSE(never->returned_ns);
    const auto other = find(lost, 0, 100);
    REQUIRE(other);
    CHECK(other->returned_ns);
}

TEST_CASE("Four A2 streams are checked apart", "[gpu_audio][a2][calibration][run]") {
    Rig rig;
    for (int i = 0; i < 4; ++i)
        rig.add();
    const auto good = rig.run(kShort);
    CHECK(good->passed());
    CHECK(good->quanta() == 4 * 64);
    CHECK(good->callbacks == 64);

    // Two streams with each other's output: right for the other, wrong here.
    Rig crossed;
    for (int i = 0; i < 4; ++i)
        crossed.add();
    class Swapped final : public Engine {
      public:
        Swapped(FakeEngine& own, FakeEngine& other) : own_(own), other_(other) {}
        EngineFacts facts() const override {
            return own_.facts();
        }
        bool submit(std::span<const float> in, std::uint64_t sequence, std::uint64_t due) override {
            return own_.submit(in, sequence, due);
        }
        void service(std::uint64_t now) override {
            own_.service(now);
            other_.service(now);
        }
        std::optional<Delivery> receive(std::span<float> out) override {
            return other_.receive(out);
        }

      private:
        FakeEngine &own_, &other_;
    };
    Swapped first(*crossed.engines[0], *crossed.engines[1]);
    Swapped second(*crossed.engines[1], *crossed.engines[0]);
    crossed.streams[0].engine = &first;
    crossed.streams[1].engine = &second;
    CHECK(crossed.run(kShort)->invalid > 0);

    Rig mixed;
    mixed.add();
    mixed.add();
    mixed.engines[1]->facts_.registry_id = "another";
    CHECK_FALSE(mixed.run(kShort)->error.empty());
}

TEST_CASE("Only a real imported-memory run writes an A2 record",
          "[gpu_audio][a2][calibration][run][negative]") {
    // Measures with these facts, then asks for a record of them.
    const auto written = [](const EngineFacts& facts) {
        Rig rig;
        rig.add();
        rig.engines[0]->facts_ = facts;
        const std::vector<CellResult> cells{rig.run(kShort)};
        REQUIRE(cells[0]->passed());
        return write_record(facts, cells, "test");
    };
    const auto refused = [&](const EngineFacts& facts) {
        const auto result = written(facts);
        return result.json.empty() && !result.refusal.empty();
    };
    FakeClock clock;
    auto facts = FakeEngine(clock).facts();
    CHECK(refused(facts)); // the CPU
    facts.real_gpu = true;
    CHECK(written(facts).refusal == "staged memory");
    facts.imported_memory = true;
    auto changed = facts;
    changed.target.native_authenticated = false;
    CHECK(refused(changed));
    changed = facts;
    changed.target.sdk_modified = true;
    CHECK(refused(changed));
    changed = facts;
    changed.target.sdk_revision = "unknown";
    CHECK(refused(changed));
    // The flags are what is checked: with all of them good, a record is written.
    CHECK_FALSE(written(facts).json.empty());
    CHECK(write_record(facts, {}, "test").json.empty());
}

TEST_CASE("An A2 record names only the device that was measured",
          "[gpu_audio][a2][calibration][run][negative]") {
    const auto measure = [](const EngineFacts& facts, std::uint64_t quanta,
                            std::uint32_t block = 128) {
        Rig rig;
        rig.add();
        rig.engines[0]->facts_ = facts;
        return rig.run({.host_block_size = block, .warmup_quanta = 8, .measured_quanta = quanta});
    };
    FakeClock clock;
    const auto cpu = FakeEngine(clock).facts();
    auto gpu = cpu;
    gpu.real_gpu = true;
    gpu.imported_memory = true;

    // Enough evidence to be eligible, from the CPU, under a GPU's facts.
    const std::vector<CellResult> cells{measure(cpu, kA2MinimumPacedQuanta)};
    REQUIRE(cells[0]->passed());
    for (const bool synthetic : {false, true}) {
        const auto result = write_record(gpu, cells, "test", synthetic);
        CHECK(result.json.empty());
        CHECK(result.refusal == "a cell was measured with other facts");
    }

    // One foreign cell among good ones, whichever field differs.
    const auto good = measure(gpu, 64);
    REQUIRE_FALSE(write_record(gpu, std::vector{good, measure(gpu, 64, 64)}, "test").json.empty());
    const auto foreign = [&](auto change) {
        auto other = gpu;
        change(other);
        return write_record(gpu, std::vector{good, measure(other, 64, 64)}, "test").json.empty();
    };
    CHECK(foreign([](EngineFacts& f) { f.registry_id = "another"; }));
    CHECK(foreign([](EngineFacts& f) { f.imported_memory = false; }));
    CHECK(foreign([](EngineFacts& f) { f.target.sdk_revision = std::string(40, 'd'); }));
    CHECK(foreign([](EngineFacts& f) { f.target.slots = 3; }));

    // A finished cell is read-only, so a copy cannot claim another host shape,
    // and the record holds the shape that ran.
    static_assert(!std::is_default_constructible_v<CellResult>);
    static_assert(!std::is_constructible_v<CellResult, CellMeasurement>);
    static_assert(
        std::is_const_v<std::remove_pointer_t<decltype(std::declval<CellResult&>().operator->())>>);
    const std::vector<CellResult> full{measure(gpu, kA2MinimumPacedQuanta)};
    const auto read = read_a2_calibration(write_record(gpu, full, "test").json);
    REQUIRE(read.record);
    const auto refusal = [&](std::uint32_t block) {
        return a2_calibration_refusal(read.record.get(), gpu.target, {48'000, block, 1}, 2'000'000);
    };
    CHECK(refusal(128) == A2Refusal::None);
    CHECK(refusal(256) != A2Refusal::None);
}

TEST_CASE("An A2 record is eligible after five paced minutes and not after a smoke run",
          "[gpu_audio][a2][calibration][run]") {
    const auto refusal = [](std::uint64_t quanta, Faults faults = {}) {
        Rig rig;
        rig.add(faults);
        const auto facts = rig.engines[0]->facts();
        const std::vector<CellResult> cells{
            rig.run({.warmup_quanta = 8, .measured_quanta = quanta})};
        const auto written = write_record(facts, cells, "synthetic test run", true);
        INFO(written.refusal);
        REQUIRE_FALSE(written.json.empty());
        CHECK(read_a2_calibration(written.json).refusal == A2Refusal::SyntheticRecord);
        const auto read = read_a2_calibration(written.json, A2SyntheticRecords::Accept);
        REQUIRE(read.record);
        return a2_calibration_refusal(read.record.get(), facts.target, {48'000, 128, 1}, 2'000'000);
    };
    CHECK(refusal(64) == A2Refusal::TooFewSamples);
    CHECK(refusal(kA2MinimumPacedQuanta) == A2Refusal::None);
    CHECK(refusal(kA2MinimumPacedQuanta, {.wrong = 5'000}) == A2Refusal::FailedCell);
}

TEST_CASE("An overloaded A2 cell fails alone and the others stay in the record",
          "[gpu_audio][a2][calibration][run][negative]") {
    // Two real runs, each with one and with four streams. For every stream: the
    // last three times before the engine returned nothing more. It has two slots,
    // so the third quantum after that was refused.
    struct Recorded {
        std::vector<std::vector<std::uint64_t>> streams_us;
        std::uint64_t missed;
    };
    const Recorded runs[] = {
        {{{401, 405, 416}}, 3},
        {{{438, 422, 2122}, {392, 383, 2145}, {379, 368, 2137}, {367, 356, 2129}}, 9},
        {{{430, 530, 2721}}, 3},
        {{{416, 375, 397}, {386, 357, 352}, {374, 344, 337}, {364, 337, 324}}, 9}};
    // One and four instances with 64 frames pass. The given cell ran with 128.
    const auto written = [](const CellResult& given, bool diagnostic = false) {
        constexpr CellPlan plan{
            .host_block_size = 64, .warmup_quanta = 8, .measured_quanta = kA2MinimumPacedQuanta};
        ReportInput run;
        for (const int instances : {1, 4}) {
            Rig rig;
            for (int i = 0; i < instances; ++i)
                rig.add();
            run.facts = rig.engines[0]->facts();
            run.cells.push_back(rig.run(plan));
            REQUIRE(run.cells.back()->passed());
        }
        Rig fast;
        fast.add();
        run.back_to_back.push_back({1, run_back_to_back(fast.streams, 50, 2, 1e-4f, fast.clock)});
        (diagnostic ? run.diagnostic : run.cells).push_back(given);
        return write_record(run, "synthetic test run", true);
    };
    const auto refusal = [](const RecordResult& record, std::uint32_t block) {
        INFO(record.refusal);
        const auto read = read_a2_calibration(record.json, A2SyntheticRecords::Accept);
        REQUIRE(read.record);
        return a2_calibration_refusal(read.record.get(), read.record->target, {48'000, block, 4},
                                      5'000'000);
    };
    for (const auto& run : runs) {
        // Once among the measured quanta, and once before any of them.
        for (const std::uint64_t from : {40u, 2u}) {
            CAPTURE(run.streams_us.size(), run.streams_us[0][2], from);
            Rig rig;
            for (const auto& times : run.streams_us) {
                rig.add();
                rig.engines.back()->slots = 2;
                rig.engines.back()->recorded_from = from;
                rig.engines.back()->recorded_us = times;
            }
            const auto cell = rig.run(kShort);
            CHECK(cell->refused);
            CHECK(cell->error.empty());
            CHECK(cell->missed == run.missed);
            CHECK_FALSE(cell->passed());
            CHECK(cell->delivery_us.empty() == (from == 2));
            const auto record = written(cell);
            const bool alone = run.streams_us.size() == 1;
            CHECK(refusal(record, 128) ==
                  (alone ? A2Refusal::MoreInstancesThanMeasured : A2Refusal::FailedCell));
            // One failed instance refuses the whole rate, four only their own shape.
            CHECK(refusal(record, 64) == (alone ? A2Refusal::FailedCell : A2Refusal::None));
            // The same cell as a passed one with nothing missed: only the one
            // without times is refused.
            auto edited = record.json;
            const auto replace = [&](const std::string& from_text, const char* to) {
                const auto at = edited.find(from_text);
                REQUIRE(at != std::string::npos);
                edited.replace(at, from_text.size(), to);
            };
            replace("\"passed\": false", "\"passed\": true");
            replace("\"missed\": " + std::to_string(run.missed), "\"missed\": 0");
            CHECK(read_a2_calibration(edited, A2SyntheticRecords::Accept).refusal ==
                  (from == 2 ? A2Refusal::UnreadableRecord : A2Refusal::None));
        }
    }
    // A GPU that is lost or changes refuses too. That still voids the record.
    Rig changed;
    changed.add({.refused = 41, .moved = 40});
    const auto cell = changed.run(kShort);
    CHECK(cell->refused);
    CHECK(cell->error == "a stream's device or model changed during the run");
    CHECK(written(cell).json.empty());
    // The optional cells are for the report only, whatever happens in them.
    const auto record = written(cell, true);
    CHECK(refusal(record, 64) == A2Refusal::None);
    CHECK(refusal(record, 128) == A2Refusal::HostCellNotMeasured);
}

TEST_CASE("Optional A2 cells cannot cost a finished record", "[gpu_audio][a2][calibration][run]") {
    ReportInput report;
    for (const int instances : {1, 4}) {
        Rig rig;
        for (int i = 0; i < instances; ++i)
            rig.add();
        report.facts = rig.engines[0]->facts();
        report.cells.push_back(rig.run(kShort));
    }
    Rig fast;
    fast.add();
    report.back_to_back.push_back({1, run_back_to_back(fast.streams, 9, 2, 1e-4f, fast.clock)});
    const auto folder = std::filesystem::temp_directory_path() /
                        ("a2-optional-" + std::to_string(std::random_device{}()));
    REQUIRE(std::filesystem::create_directory(folder));
    const auto record = (folder / "record.json").string();
    const auto path = (folder / "report.json").string();
    const auto read = [](const std::string& name) {
        std::ifstream file(name);
        return std::string(std::istreambuf_iterator<char>(file), {});
    };
    // It breaks off in its second cell, and then before its first.
    for (const bool first : {true, false}) {
        std::string saved;
        const auto optional = [&] {
            saved = read(record);
            if (first)
                report.diagnostic.push_back(report.cells.front());
            throw std::bad_alloc();
        };
        CHECK(save_results(report, record, path, "synthetic test run", optional, true).empty());
        CHECK(read_a2_calibration(saved, A2SyntheticRecords::Accept).record);
        CHECK(read(record) == saved);
        CHECK(read(path) == write_report(report) + "\n");
        std::filesystem::remove(record);
    }
    // Without a record the reason stays, and the optional cells still run.
    bool ran = false;
    report.back_to_back.clear();
    CHECK_FALSE(save_results(
                    report, record, path, "synthetic test run", [&] { ran = true; }, true)
                    .empty());
    CHECK(ran);
    CHECK_FALSE(std::filesystem::exists(record));
    std::filesystem::remove_all(folder);
}

TEST_CASE("An A2 cell can end at its first failure with the same verdict",
          "[gpu_audio][a2][calibration][run]") {
    const auto run = [](Faults faults, bool stop) {
        Rig rig;
        rig.add(faults);
        auto plan = kShort;
        plan.stop_on_failure = stop;
        const auto cell = rig.run(plan);
        CHECK((rig.engines[0]->deadlines.size() == 72) == (cell->passed() || !stop));
        return cell;
    };
    CHECK(run({}, true)->passed());
    CHECK(run({}, true)->quanta() == 64);
    for (const auto& faults : {Faults{.slow = 40}, Faults{.wrong = 40}, Faults{.not_a_number = 40},
                               Faults{.failed = 40}, Faults{.wrong = 2}}) {
        CHECK_FALSE(run(faults, false)->passed());
        const auto cell = run(faults, true);
        CHECK_FALSE(cell->passed());
        CHECK(cell->error.empty());
        CHECK_FALSE(cell->failure_blocks.empty());
    }
}

TEST_CASE("A back-to-back A2 run keeps the slots full and checks every result",
          "[gpu_audio][a2][calibration][run]") {
    const auto run = [](std::uint32_t slots, Faults faults = {}, int streams = 1) {
        Rig rig;
        for (int i = 0; i < streams; ++i)
            rig.add(faults, 1'000'000);
        return run_back_to_back(rig.streams, 100, slots, 1e-4f, rig.clock);
    };
    const auto one = run(1);
    CHECK(one.quanta == 100);
    CHECK(one.failed == 0);
    CHECK(one.error.empty());
    // One 2,667 us quantum per millisecond, less the polling step.
    CHECK(one.times_realtime(1) > 2.5);
    CHECK(one.times_realtime(1) < 2.7);
    // The fake runs submissions side by side, so two slots double it.
    CHECK(run(2).times_realtime(1) > 1.9 * one.times_realtime(1));
    const auto four = run(1, {}, 4);
    CHECK(four.quanta == 400);
    CHECK(four.times_realtime(4) < 2.7);

    CHECK(run(2, {.wrong = 40}).failed == 1);
    CHECK(run(2, {.not_a_number = 40}).failed == 1);
    CHECK(run(2, {.failed = 40}).failed == 1);
    CHECK_FALSE(run(2, {.refused = 40}).error.empty());
    CHECK_FALSE(run(2, {.skipped = 40}).error.empty());
    const auto lost = run(2, {.lost = 40});
    CHECK_FALSE(lost.error.empty());
    CHECK(lost.failed == 60);
}

TEST_CASE("A GPU that fails after the paced cells gets no A2 record",
          "[gpu_audio][a2][calibration][run][negative]") {
    // Every paced cell passes. Only the last group of the back-to-back runs has
    // the fault, and only in its last stream.
    const auto refusal = [](Faults fault, bool other_gpu = false) {
        Rig paced;
        paced.add();
        ReportInput run{.facts = paced.engines[0]->facts(), .cells = {paced.run(kShort)}};
        REQUIRE(run.cells[0]->passed());
        for (const std::uint32_t instances : {1u, 4u}) {
            Rig rig;
            for (std::uint32_t i = 0; i < instances; ++i)
                rig.add(instances == 4 && i == 3 ? fault : Faults{});
            if (other_gpu && instances == 4)
                for (auto& engine : rig.engines)
                    engine->facts_.registry_id = "another";
            run.back_to_back.push_back(
                {instances, run_back_to_back(rig.streams, 50, 2, 1e-4f, rig.clock)});
        }
        const auto record = write_record(run, "test", true);
        CHECK(record.json.empty() == !record.refusal.empty());
        return record.refusal;
    };
    CHECK(refusal({}).empty());
    CHECK(refusal({.moved = 49}) == "back to back: the GPU was lost or changed during the run");
    CHECK(refusal({.lost = 40}) == "back to back: a stream stopped delivering");
    CHECK(refusal({.refused = 40}) == "back to back: a stream refused a quantum");
    CHECK(refusal({.failed = 49}) == "back to back: wrong or failed output");
    CHECK(refusal({.wrong = 49}) == "back to back: wrong or failed output");
    CHECK(refusal({}, true) == "a back-to-back run was measured with other facts");

    Rig paced;
    paced.add();
    const ReportInput incomplete{.facts = paced.engines[0]->facts(), .cells = {paced.run(kShort)}};
    CHECK(write_record(incomplete, "test", true).refusal == "no back-to-back run");
}

TEST_CASE("The A2 calibration run keeps pace on the real clock",
          "[gpu_audio][a2][calibration][run]") {
    // The engine answers at once, so only the pacing takes time.
    class Instant final : public Engine {
      public:
        EngineFacts facts() const override {
            return {};
        }
        bool submit(std::span<const float> input, std::uint64_t sequence, std::uint64_t) override {
            output_.assign(input.size(), 0.0f);
            model_.process(input, output_);
            sequence_ = sequence;
            return true;
        }
        void service(std::uint64_t) override {}
        std::optional<Delivery> receive(std::span<float> output) override {
            if (!sequence_)
                return std::nullopt;
            std::copy(output_.begin(), output_.end(), output.begin());
            return Delivery{*std::exchange(sequence_, std::nullopt), true};
        }

      private:
        FakeModel model_;
        std::vector<float> output_;
        std::optional<std::uint64_t> sequence_;
    };
    constexpr auto kMinElapsedNs = 31 * 2'666'666ull;
    constexpr int kMaxAttempts = 10;

    const auto run = [&](Clock& clock) -> int {
        for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
            Instant engine;
            FakeModel model;
            const std::vector<Stream> streams{{&engine, &model}};
            const auto start = clock.now_ns();
            const auto result = run_paced_cell({.measured_quanta = 32}, streams, clock);
            const auto elapsed = clock.now_ns() - start;
            CAPTURE(attempt, elapsed, result->error, result->invalid, result->missed, result->late);

            // A scheduling delay can skip collection between callbacks. The next
            // submission overwrites the pending answer and the cell ends early.
            const bool disturbed =
                result->error == "a stream delivered a quantum out of order" &&
                result->invalid == 1 && result->late == 0 && !result->refused &&
                result->unexpected && result->unexpected->expected &&
                result->unexpected->sequence > *result->unexpected->expected &&
                result->missed ==
                    result->unexpected->sequence - *result->unexpected->expected + 1 &&
                !result->failure_blocks.empty() &&
                std::ranges::all_of(result->failure_blocks, [](const BlockTimes& block) {
                    return block.callback_started_ns >= block.callback_scheduled_ns;
                });
            if (disturbed) {
                WARN("Attempt " << attempt << " ended after " << elapsed
                                << " ns: " << result->error);
                continue;
            }

            REQUIRE(result->passed());
            REQUIRE(result->quanta() == 32);
            REQUIRE(elapsed >= kMinElapsedNs);
            return attempt;
        }
        FAIL("Every pacing attempt lost a pending answer after a scheduling delay");
    };

    SECTION("one scheduling delay aborts the first attempt") {
        FakeClock clock;
        clock.stall_on_pause = 1'500;
        const auto attempts = run(clock);
        CHECK(attempts == 2);
    }
    SECTION("an undisturbed run takes at least 31 quanta on the real clock") {
        SteadyClock clock;
        run(clock);
    }
}

TEST_CASE("The A2 calibration models and inputs are valid and the same everywhere",
          "[gpu_audio][a2][calibration][run]") {
    const ModelFixture lite(A2Kind::kLite), full(A2Kind::kFull);
    for (const auto* model : {&lite, &full}) {
        CHECK(validate_a2_spec(model->spec(kQuantumFrames)).accepted());
        const auto weights = model->weights();
        // A zero weight would hide an error in what it multiplies.
        CHECK(std::none_of(weights.begin(), weights.end(), [](float w) { return w == 0.0f; }));
        CHECK(std::all_of(weights.begin(), weights.end(),
                          [](float w) { return w >= -1.0f && w <= 1.0f; }));
    }
    CHECK(lite.weights().size() == a2_weight_count(A2Kind::kLite));
    CHECK(full.weights().size() == a2_weight_count(A2Kind::kFull));
    // A changed hash means that older reports used another model or input.
    CHECK(lite.sha256() == "a4a6e10adc8a5f9a5e24d8454e3413e010c0714debcf4e47f054b8915e12c777");
    CHECK(full.sha256() == "3e90680a71f30772da78946f74e2fea8df5d1e136591cd52ffd1de1b9c133062");
    CHECK(input_sha256(0, 1024) ==
          "76d445d055e7142f46fb3cdd2343183d6abfe5ab612a6b00bc67b8c97186b66a");
    CHECK(input_sha256(1, 1024) != input_sha256(0, 1024));

    // The stream does not depend on how it is cut into blocks.
    StreamInput whole(3), parts(3);
    std::vector<float> a(256), b(256);
    whole.fill(a);
    parts.fill(std::span(b).first(100));
    parts.fill(std::span(b).subspan(100));
    CHECK(a == b);
    CHECK(std::all_of(a.begin(), a.end(), [](float x) { return x >= -0.5f && x < 0.5f; }));
}

TEST_CASE("The A2 report names its fixtures and shows failed cells",
          "[gpu_audio][a2][calibration][run]") {
    Rig good, bad;
    good.add();
    good.add();
    bad.add({.wrong = 40});
    Rig fast;
    fast.add();
    const ModelFixture model(A2Kind::kLite);
    const auto text = write_report(
        {.facts = good.engines[0]->facts(),
         .model_sha256 = model.sha256(),
         .cells = {good.run(kShort), bad.run(kShort)},
         .back_to_back = {{1, run_back_to_back(fast.streams, 50, 2, 1e-4f, fast.clock)}}});
    const auto report = choc::json::parse(text);
    CHECK(report["model_sha256"].getString() == model.sha256());
    REQUIRE(report["input_sha256"].size() == 2);
    CHECK(report["input_sha256"][0].getString() == input_sha256(0, 1024));
    CHECK_FALSE(report["real_gpu"].getBool());
    REQUIRE(report["cells"].size() == 2);
    CHECK(report["cells"][0]["passed"].getBool());
    CHECK(report["cells"][0]["cold_start_us"].getInt64() >= 700);
    CHECK_FALSE(report["cells"][1]["passed"].getBool());
    CHECK(report["cells"][1]["invalid"].getInt64() == 1);
    CHECK(report["cells"][0]["failure_blocks"].size() == 0);
    const auto blocks = report["cells"][1]["failure_blocks"];
    REQUIRE(blocks.size() > 0);
    CHECK(blocks[0]["due_ns"].getInt64() > blocks[0]["submitted_ns"].getInt64());
    CHECK(blocks[0]["returned_ns"].getInt64() > blocks[0]["submitted_ns"].getInt64());
    CHECK(report["back_to_back"][0]["quanta"].getInt64() == 50);
    // A report is not a record.
    CHECK(read_a2_calibration(text, A2SyntheticRecords::Accept).refusal ==
          A2Refusal::UnreadableRecord);
}
