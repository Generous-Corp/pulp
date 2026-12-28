#include "a2_calibration_run.hpp"

#include "a2_calibration_fixture.hpp"

#include <choc/text/choc_JSON.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <limits>
#include <system_error>
#include <thread>

#if defined(__APPLE__)
#include <pthread.h>
#endif

namespace pulp::test::a2 {
namespace {

using gpu_audio::detail::A2RecordKind;
using gpu_audio::detail::A2Refusal;
using gpu_audio::detail::A2SyntheticRecords;

constexpr std::uint64_t kSecondNs = 1'000'000'000;

std::uint64_t to_us_rounded_up(std::uint64_t ns) {
    return std::max<std::uint64_t>(1, (ns + 999) / 1000);
}

struct InFlight {
    std::uint64_t block = 0; // index in the block times, if it has one
    std::uint64_t sequence = 0;
    std::uint64_t submitted_ns = 0;
    std::uint64_t due_ns = 0;
    bool due_on_submission = false;
    std::vector<float> expected;
};

struct StreamState {
    explicit StreamState(std::uint64_t index) : input(index) {}
    StreamInput input;
    std::deque<InFlight> in_flight;
};

} // namespace

std::uint64_t SteadyClock::now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

bool use_worker_priority() {
#if defined(__APPLE__)
    return pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0;
#else
    return true;
#endif
}

void SteadyClock::pause() {
    std::this_thread::sleep_for(std::chrono::microseconds(20));
}

std::uint64_t CellMeasurement::quanta() const {
    std::uint64_t total = 0;
    for (const auto& [time, count] : delivery_us)
        total += count;
    return total;
}

std::uint64_t CellMeasurement::percentile_us(std::uint64_t percent) const {
    const auto rank = (quanta() * percent + 99) / 100;
    std::uint64_t seen = 0;
    for (const auto& [time, count] : delivery_us)
        if ((seen += count) >= rank)
            return time;
    return 0;
}

std::uint64_t CellMeasurement::worst_us() const {
    return delivery_us.empty() ? 0 : delivery_us.rbegin()->first;
}

bool CellMeasurement::passed() const {
    return error.empty() && !delivery_us.empty() && missed == 0 && late == 0 && invalid == 0;
}

std::uint64_t callback_start_ns(const CellPlan& plan, std::uint64_t index) {
    const auto frames = index * plan.host_block_size;
    return frames / plan.host_sample_rate * kSecondNs +
           frames % plan.host_sample_rate * kSecondNs / plan.host_sample_rate;
}

std::uint64_t quanta_through(const CellPlan& plan, std::uint64_t index) {
    return (index + 1) * plan.host_block_size * kModelRate /
           (std::uint64_t{plan.host_sample_rate} * kQuantumFrames);
}

CellResult run_paced_cell(const CellPlan& plan, std::span<const Stream> streams, Clock& clock) {
    CellMeasurement result;
    result.host = {.sample_rate = plan.host_sample_rate,
                   .block_size = plan.host_block_size,
                   .instances = static_cast<std::uint32_t>(streams.size())};
    if (streams.empty() || plan.host_sample_rate == 0 || plan.host_block_size == 0 ||
        plan.lead_quanta == 0 || plan.measured_quanta == 0) {
        result.error = "invalid plan";
        return CellResult(std::move(result));
    }
    result.facts = streams.front().engine->facts();
    const auto unchanged = [&] {
        return std::all_of(streams.begin(), streams.end(), [&](const Stream& stream) {
            return stream.engine->facts() == result.facts;
        });
    };
    if (!unchanged()) {
        result.error = "streams use different devices or models";
        return CellResult(std::move(result));
    }
    std::vector<StreamState> states;
    for (std::size_t i = 0; i < streams.size(); ++i)
        states.emplace_back(i);

    const auto total = plan.warmup_quanta + plan.measured_quanta;
    std::vector<float> input(kQuantumFrames), output(kQuantumFrames);

    // A ring, allocated here, so a block costs only a few stored numbers.
    constexpr auto kNoBlock = std::numeric_limits<std::uint64_t>::max();
    std::vector<BlockTimes> blocks(kBlockTimes);
    std::uint64_t block_count = 0;
    bool keep_blocks = true;
    // A short run-in, so the first callback is not already late.
    const auto origin = clock.now_ns() + callback_start_ns(plan, 1);
    const auto from_origin = [&](std::uint64_t time_ns) {
        return static_cast<std::int64_t>(time_ns - origin);
    };

    const auto collect = [&] {
        for (std::size_t i = 0; i < streams.size(); ++i) {
            streams[i].engine->service(clock.now_ns());
            while (const auto delivery = streams[i].engine->receive(output)) {
                const auto now = clock.now_ns();
                auto& waiting = states[i].in_flight;
                if (waiting.empty() || waiting.front().sequence != delivery->sequence) {
                    ++result.invalid;
                    result.error = "a stream delivered a quantum out of order";
                    result.unexpected = {.stream = static_cast<std::uint32_t>(i),
                                         .sequence = delivery->sequence,
                                         .returned_ns = from_origin(now)};
                    if (!waiting.empty())
                        result.unexpected->expected = waiting.front().sequence;
                    for (const auto& quantum : waiting)
                        if (quantum.sequence == delivery->sequence && quantum.block != kNoBlock &&
                            block_count - quantum.block <= kBlockTimes)
                            blocks[quantum.block % kBlockTimes].returned_ns = from_origin(now);
                    return;
                }
                const auto quantum = std::move(waiting.front());
                waiting.pop_front();
                if (quantum.block != kNoBlock && block_count - quantum.block <= kBlockTimes)
                    blocks[quantum.block % kBlockTimes].returned_ns = from_origin(now);
                if (!delivery->succeeded) {
                    ++result.missed;
                    continue;
                }
                bool correct = true;
                for (std::size_t frame = 0; frame < kQuantumFrames; ++frame) {
                    const auto residual = std::abs(output[frame] - quantum.expected[frame]);
                    // Also false for a residual that is not a number.
                    correct = residual <= plan.tolerance && correct;
                    if (std::isfinite(residual))
                        result.worst_residual = std::max(result.worst_residual, residual);
                }
                if (!correct)
                    ++result.invalid;
                const auto elapsed = to_us_rounded_up(now - quantum.submitted_ns);
                if (quantum.sequence == 0)
                    result.first_delivery_us = std::max(result.first_delivery_us, elapsed);
                if (quantum.sequence < plan.warmup_quanta) {
                    result.warmup_worst_us = std::max(result.warmup_worst_us, elapsed);
                    continue;
                }
                ++result.delivery_us[elapsed];
                if (now > quantum.due_ns || quantum.due_on_submission)
                    ++result.late;
            }
        }
    };

    const auto ended = [&] {
        return !result.error.empty() || result.refused ||
               (plan.stop_on_failure && result.missed + result.late + result.invalid != 0);
    };
    std::uint64_t submitted = 0;
    std::uint64_t taker = 0; // the callback that takes the quantum being submitted
    for (std::uint64_t callback = 0; submitted < total && !ended(); ++callback) {
        const auto start = origin + callback_start_ns(plan, callback);
        while (clock.now_ns() < start && !ended()) {
            collect();
            clock.pause();
        }
        const auto started = clock.now_ns();
        // From the first failure on, new blocks must not push out the ones that
        // led to it. An overdue block counts, because it may never come back.
        keep_blocks = keep_blocks && result.missed + result.late + result.invalid == 0 &&
                      std::none_of(states.begin(), states.end(), [&](const StreamState& state) {
                          return !state.in_flight.empty() &&
                                 state.in_flight.front().sequence >= plan.warmup_quanta &&
                                 state.in_flight.front().due_ns < start;
                      });
        const auto end = std::min(total, quanta_through(plan, callback));
        const bool measured = end > submitted && end > plan.warmup_quanta;
        for (; submitted < end && !ended(); ++submitted) {
            while (quanta_through(plan, taker) <= submitted + plan.lead_quanta)
                ++taker;
            const auto due = origin + callback_start_ns(plan, taker);
            for (std::size_t i = 0; i < streams.size(); ++i) {
                InFlight quantum{.block = keep_blocks ? block_count++ : kNoBlock,
                                 .sequence = submitted,
                                 .due_ns = due,
                                 .due_on_submission = due <= start};
                quantum.expected.resize(kQuantumFrames);
                states[i].input.fill(input);
                streams[i].reference->process(input, quantum.expected);
                quantum.submitted_ns = clock.now_ns();
                result.worst_submit_delay_us = std::max(
                    result.worst_submit_delay_us, to_us_rounded_up(quantum.submitted_ns - start));
                if (keep_blocks)
                    blocks[quantum.block % kBlockTimes] = {
                        .stream = static_cast<std::uint32_t>(i),
                        .sequence = submitted,
                        .callback_scheduled_ns = from_origin(start),
                        .callback_started_ns = from_origin(started),
                        .submitted_ns = from_origin(quantum.submitted_ns),
                        .due_ns = from_origin(due)};
                if (!streams[i].engine->submit(input, submitted, due)) {
                    // The stream has a gap now, so nothing after it is valid.
                    ++result.missed;
                    result.refused = true;
                    break;
                }
                states[i].in_flight.push_back(std::move(quantum));
            }
        }
        result.callbacks += measured && !ended() ? 1 : 0;
    }

    // What is still in flight gets one second, then counts as missed.
    const auto give_up = clock.now_ns() + kSecondNs;
    const auto waiting = [&] {
        return std::any_of(states.begin(), states.end(),
                           [](const StreamState& state) { return !state.in_flight.empty(); });
    };
    while (result.error.empty() && waiting() && clock.now_ns() < give_up) {
        collect();
        clock.pause();
    }
    for (const auto& state : states)
        result.missed += state.in_flight.size();
    if (!unchanged() && result.error.empty())
        result.error = "a stream's device or model changed during the run";
    if (!result.passed()) {
        const auto kept = std::min<std::uint64_t>(block_count, kBlockTimes);
        for (auto index = block_count - kept; index < block_count; ++index)
            result.failure_blocks.push_back(blocks[index % kBlockTimes]);
    }
    return CellResult(std::move(result));
}

double ThroughputResult::times_realtime(std::uint32_t streams) const {
    if (elapsed_ns == 0 || streams == 0)
        return 0.0;
    const auto audio_ns = static_cast<double>(quanta) / streams * kQuantumFrames * kSecondNs /
                          static_cast<double>(kModelRate);
    return audio_ns / static_cast<double>(elapsed_ns);
}

ThroughputResult run_back_to_back(std::span<const Stream> streams, std::uint64_t quanta_per_stream,
                                  std::uint32_t slots, float tolerance, Clock& clock) {
    ThroughputResult result;
    if (streams.empty() || quanta_per_stream == 0 || slots == 0) {
        result.error = "invalid plan";
        return result;
    }
    result.facts = streams.front().engine->facts();
    const auto unchanged = [&] {
        return std::ranges::all_of(
            streams, [&](const Stream& stream) { return stream.engine->facts() == result.facts; });
    };
    if (!unchanged()) {
        result.error = "the streams do not share one GPU";
        return result;
    }
    // Inputs and expected outputs come first, so the CPU model is not timed.
    struct Work {
        std::vector<float> input, expected;
        std::uint64_t submitted = 0, received = 0;
    };
    const auto frames = static_cast<std::size_t>(quanta_per_stream) * kQuantumFrames;
    std::vector<Work> work(streams.size());
    const auto quantum = [](std::vector<float>& samples, std::uint64_t index) {
        return std::span(samples).subspan(static_cast<std::size_t>(index) * kQuantumFrames,
                                          kQuantumFrames);
    };
    for (std::size_t i = 0; i < streams.size(); ++i) {
        work[i].input.resize(frames);
        work[i].expected.resize(frames);
        StreamInput(i).fill(work[i].input);
        for (std::uint64_t q = 0; q < quanta_per_stream; ++q)
            streams[i].reference->process(quantum(work[i].input, q), quantum(work[i].expected, q));
    }

    std::vector<float> output(kQuantumFrames);
    const auto total = quanta_per_stream * streams.size();
    const auto start = clock.now_ns();
    auto last_progress = start;
    while (result.quanta + result.failed < total) {
        for (std::size_t i = 0; i < streams.size(); ++i) {
            auto& engine = *streams[i].engine;
            auto& mine = work[i];
            while (mine.submitted < quanta_per_stream && mine.submitted - mine.received < slots) {
                // No callback waits for this result, so it is never due.
                if (!engine.submit(quantum(mine.input, mine.submitted), mine.submitted,
                                   std::numeric_limits<std::uint64_t>::max())) {
                    result.error = "a stream refused a quantum";
                    return result;
                }
                ++mine.submitted;
            }
            engine.service(clock.now_ns());
            while (const auto delivery = engine.receive(output)) {
                if (mine.received == mine.submitted || delivery->sequence != mine.received) {
                    result.error = "a stream delivered a quantum out of order";
                    return result;
                }
                const auto expected = quantum(mine.expected, mine.received++);
                bool correct = delivery->succeeded;
                for (std::size_t frame = 0; frame < kQuantumFrames; ++frame)
                    correct = std::abs(output[frame] - expected[frame]) <= tolerance && correct;
                ++(correct ? result.quanta : result.failed);
                last_progress = clock.now_ns();
            }
        }
        if (clock.now_ns() - last_progress > kSecondNs) {
            result.failed = total - result.quanta;
            result.error = "a stream stopped delivering";
            break;
        }
        clock.pause();
    }
    result.elapsed_ns = clock.now_ns() - start;
    if (result.error.empty() && !unchanged())
        result.error = "the GPU was lost or changed during the run";
    return result;
}

RecordResult write_record(const ReportInput& run, const std::string& measured_at, bool synthetic) {
    if (run.back_to_back.empty())
        return {.refusal = "no back-to-back run"};
    for (const auto& [instances, result] : run.back_to_back) {
        if (!result.error.empty())
            return {.refusal = "back to back: " + result.error};
        if (result.failed != 0)
            return {.refusal = "back to back: wrong or failed output"};
        if (result.facts != run.facts)
            return {.refusal = "a back-to-back run was measured with other facts"};
    }
    return write_record(run.facts, run.cells, measured_at, synthetic);
}

RecordResult write_record(const EngineFacts& facts, std::span<const CellResult> cells,
                          const std::string& measured_at, bool synthetic) {
    const auto& target = facts.target;
    if (!synthetic) {
        if (!facts.real_gpu)
            return {.refusal = "not a GPU"};
        if (!facts.imported_memory)
            return {.refusal = "staged memory"};
        if (!target.native_authenticated)
            return {.refusal = "native GPU identity unavailable"};
        if (target.sdk_modified)
            return {.refusal = "modified SDK"};
    }
    for (const auto& cell : cells) {
        if (!cell->error.empty())
            return {.refusal = cell->error};
        if (cell->facts != facts)
            return {.refusal = "a cell was measured with other facts"};
    }

    const auto integer = [](std::uint64_t value) { return static_cast<std::int64_t>(value); };
    auto rows = choc::value::createEmptyArray();
    for (const auto& cell : cells) {
        auto samples = choc::value::createEmptyArray();
        for (const auto& [time, count] : cell->delivery_us) {
            auto pair = choc::value::createEmptyArray();
            pair.addArrayElement(integer(time));
            pair.addArrayElement(integer(count));
            samples.addArrayElement(pair);
        }
        rows.addArrayElement(choc::json::create(
            "host_sample_rate", integer(cell->host.sample_rate), "host_block_size",
            integer(cell->host.block_size), "instances", integer(cell->host.instances),
            "paced_callbacks", integer(cell->callbacks), "delivery_us", samples, "summary",
            choc::json::create(
                "quanta", integer(cell->quanta()), "worst_us", integer(cell->worst_us()), "p95_us",
                integer(cell->percentile_us(95)), "p99_us", integer(cell->percentile_us(99))),
            "missed", integer(cell->missed), "late", integer(cell->late), "invalid",
            integer(cell->invalid), "passed", cell->passed()));
    }
    const auto document = choc::json::create(
        "schema", "pulp.gpu-a2-calibration", "schema_version", std::int64_t{1}, "synthetic",
        synthetic, "measured_at", measured_at, "sdk",
        choc::json::create("revision", target.sdk_revision, "modified", target.sdk_modified,
                           "dawn_revision", target.dawn_revision, "a2_program_sha256",
                           target.program_sha256),
        "machine",
        choc::json::create("hardware_model", target.hardware_model, "macos_build",
                           target.macos_build),
        "gpu",
        choc::json::create("name", target.gpu_name, "vendor_id", integer(target.gpu_vendor_id),
                           "device_id", integer(target.gpu_device_id), "native_device_id",
                           integer(target.native_device_id), "native_authenticated",
                           target.native_authenticated, "registry_id", facts.registry_id),
        "model",
        choc::json::create("kind", target.kind == A2RecordKind::Lite ? "lite" : "full",
                           "sample_rate", integer(target.model_sample_rate), "block_size",
                           integer(target.model_block_size), "slots", integer(target.slots)),
        "cells", rows);
    auto json = choc::json::toString(document, true);
    // The product's own reader has the last word on what was written.
    if (gpu_audio::detail::read_a2_calibration(json, synthetic ? A2SyntheticRecords::Accept
                                                               : A2SyntheticRecords::Refuse)
            .refusal != A2Refusal::None)
        return {.refusal = "the reader does not accept the record"};
    return {.json = std::move(json)};
}

std::string write_report(const ReportInput& report) {
    constexpr std::uint64_t kHashedQuanta = 1024;
    const auto integer = [](std::uint64_t value) { return static_cast<std::int64_t>(value); };
    std::uint32_t streams = 0;
    auto cells = choc::value::createEmptyArray(), diagnostic = choc::value::createEmptyArray();
    const auto add = [&](const CellResult& cell, choc::value::Value& rows) {
        streams = std::max(streams, cell->host.instances);
        auto blocks = choc::value::createEmptyArray();
        for (const auto& times : cell->failure_blocks) {
            auto block = choc::json::create("stream", integer(times.stream), "sequence",
                                            integer(times.sequence), "callback_scheduled_ns",
                                            times.callback_scheduled_ns, "callback_started_ns",
                                            times.callback_started_ns, "submitted_ns",
                                            times.submitted_ns, "due_ns", times.due_ns);
            if (times.returned_ns)
                block.addMember("returned_ns", *times.returned_ns);
            blocks.addArrayElement(block);
        }
        auto unexpected = choc::value::createEmptyArray();
        if (const auto& delivery = cell->unexpected) {
            auto entry = choc::json::create("stream", integer(delivery->stream), "sequence",
                                            integer(delivery->sequence), "returned_ns",
                                            delivery->returned_ns);
            if (delivery->expected)
                entry.addMember("expected_sequence", integer(*delivery->expected));
            unexpected.addArrayElement(entry);
        }
        rows.addArrayElement(choc::json::create(
            "host_sample_rate", integer(cell->host.sample_rate), "host_block_size",
            integer(cell->host.block_size), "instances", integer(cell->host.instances), "passed",
            cell->passed(), "refused", cell->refused, "error", cell->error, "paced_callbacks",
            integer(cell->callbacks), "quanta", integer(cell->quanta()), "worst_us",
            integer(cell->worst_us()), "p95_us", integer(cell->percentile_us(95)), "p99_us",
            integer(cell->percentile_us(99)), "missed", integer(cell->missed), "late",
            integer(cell->late), "invalid", integer(cell->invalid), "cold_start_us",
            integer(cell->first_delivery_us), "warmup_worst_us", integer(cell->warmup_worst_us),
            "worst_submit_delay_us", integer(cell->worst_submit_delay_us), "worst_residual",
            static_cast<double>(cell->worst_residual), "failure_blocks", blocks,
            "unexpected_deliveries", unexpected));
    };
    for (const auto& cell : report.cells)
        add(cell, cells);
    for (const auto& cell : report.diagnostic)
        add(cell, diagnostic);
    auto back_to_back = choc::value::createEmptyArray();
    for (const auto& [instances, result] : report.back_to_back) {
        streams = std::max(streams, instances);
        back_to_back.addArrayElement(choc::json::create(
            "instances", integer(instances), "quanta", integer(result.quanta), "failed",
            integer(result.failed), "elapsed_us", integer(result.elapsed_ns / 1000),
            "times_realtime_per_stream", result.times_realtime(instances), "error", result.error));
    }
    auto inputs = choc::value::createEmptyArray();
    for (std::uint32_t stream = 0; stream < streams; ++stream)
        inputs.addArrayElement(input_sha256(stream, kHashedQuanta));
    const auto& target = report.facts.target;
    return choc::json::toString(
        choc::json::create("kind", target.kind == A2RecordKind::Lite ? "lite" : "full", "gpu_name",
                           target.gpu_name, "real_gpu", report.facts.real_gpu, "imported_memory",
                           report.facts.imported_memory, "sdk_revision", target.sdk_revision,
                           "sdk_modified", target.sdk_modified, "model_sha256", report.model_sha256,
                           "input_quanta_hashed", integer(kHashedQuanta), "input_sha256", inputs,
                           "cells", cells, "diagnostic_cells", diagnostic, "back_to_back",
                           back_to_back),
        true);
}

bool same_file(const std::string& a, const std::string& b) {
    namespace fs = std::filesystem;
    std::error_code error;
    if (fs::equivalent(a, b, error) && !error)
        return true;
    std::error_code left, right;
    const auto first = fs::weakly_canonical(a, left), second = fs::weakly_canonical(b, right);
    // A path that cannot be resolved is not proven to be another one.
    return left || right || first == second;
}

bool save_file(const std::string& path, const std::string& text) {
    // "x" creates the file or fails, so a file that already has the name stays,
    // whoever made it, and only a file made here is ever removed.
    std::string partial;
    std::FILE* file = nullptr;
    for (int i = 0; i < 100 && file == nullptr; ++i) {
        partial = path + ".partial-" + std::to_string(i);
        file = std::fopen(partial.c_str(), "wbx");
    }
    if (file == nullptr)
        return false;
    const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size() &&
                         std::fputc('\n', file) != EOF;
    std::error_code error;
    if (std::fclose(file) == 0 && written)
        std::filesystem::rename(partial, path, error);
    else
        error = std::make_error_code(std::errc::io_error);
    if (!error)
        return true;
    std::error_code ignored;
    std::filesystem::remove(partial, ignored);
    return false;
}

std::string save_results(ReportInput& report, const std::string& record_path,
                         const std::string& report_path, const std::string& measured_at,
                         const std::function<void()>& optional, bool synthetic) {
    const auto save = [&]() -> std::string {
        if (!save_file(report_path, write_report(report)))
            return "the report could not be saved";
        const auto record = write_record(report, measured_at, synthetic);
        if (record.json.empty())
            return record.refusal;
        // Two new names can turn out to be one file, for example by letter case.
        if (same_file(record_path, report_path))
            return "the record and the report need different files";
        return save_file(record_path, record.json) ? "" : "the record could not be saved";
    };
    const auto refusal = save();
    // The report again, with the optional cells that ended. If that fails, the
    // first one stays.
    const std::function<void()> again = [&] {
        if (!same_file(record_path, report_path))
            (void)save_file(report_path, write_report(report));
    };
    for (const auto& step : {optional, optional ? again : nullptr}) {
        try {
            if (step)
                step();
        } catch (const std::exception& error) {
            std::printf("diagnosis: %s\n", error.what());
        }
    }
    return refusal;
}

} // namespace pulp::test::a2
