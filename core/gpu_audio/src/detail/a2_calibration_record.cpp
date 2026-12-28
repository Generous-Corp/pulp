#include "a2_calibration_record.hpp"

#include <choc/text/choc_JSON.h>

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <limits>
#include <utility>

namespace pulp::gpu_audio::detail {
namespace {

using choc::value::ValueView;

constexpr std::string_view kSchema = "pulp.gpu-a2-calibration";
constexpr std::uint64_t kSchemaVersion = 1;
constexpr std::size_t kMaximumBytes = 1u << 20;
constexpr std::size_t kMaximumCells = 256;
constexpr std::size_t kMaximumDepth = 8;

struct Malformed {};

void require(bool condition) {
    if (!condition)
        throw Malformed{};
}

// The parser is recursive and stops at the end of the root value. Bound the
// nesting, and require the root object to be the whole text.
bool single_shallow_object(std::string_view text) noexcept {
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
    std::size_t depth = 0;
    bool quoted = false, closed = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\0')
            return false;
        if (quoted) {
            if (c == '\\')
                ++i;
            else if (c == '"')
                quoted = false;
            continue;
        }
        if (space(c))
            continue;
        if (closed || (depth == 0 && c != '{'))
            return false;
        if (c == '"') {
            quoted = true;
        } else if (c == '{' || c == '[') {
            if (++depth > kMaximumDepth)
                return false;
        } else if (c == '}' || c == ']') {
            closed = --depth == 0;
        }
    }
    return closed;
}

// Exactly these members: a missing or an unknown one is refused.
void require_members(const ValueView& object, std::initializer_list<const char*> names) {
    require(object.isObject() && object.size() == names.size());
    for (const auto* name : names)
        require(object.hasObjectMember(name));
}

std::uint64_t number(const ValueView& object, const char* name,
                     std::uint64_t maximum = std::numeric_limits<std::int64_t>::max()) {
    const auto value = object[name];
    require(value.isInt64() && value.getInt64() >= 0);
    const auto result = static_cast<std::uint64_t>(value.getInt64());
    require(result <= maximum);
    return result;
}

std::uint32_t positive_u32(const ValueView& object, const char* name) {
    const auto value = number(object, name, std::numeric_limits<std::uint32_t>::max());
    require(value != 0);
    return static_cast<std::uint32_t>(value);
}

bool boolean(const ValueView& object, const char* name) {
    const auto value = object[name];
    require(value.isBool());
    return value.getBool();
}

std::string text(const ValueView& object, const char* name) {
    const auto value = object[name];
    require(value.isString());
    std::string result(value.getString());
    require(!result.empty() && result.size() <= 256);
    return result;
}

bool lower_hex(std::string_view value, std::size_t digits) noexcept {
    return value.size() == digits && std::all_of(value.begin(), value.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

std::string hex(const ValueView& object, const char* name, std::size_t digits) {
    auto result = text(object, name);
    require(lower_hex(result, digits));
    return result;
}

A2CalibrationCell read_cell(const ValueView& value) {
    require_members(value, {"host_sample_rate", "host_block_size", "instances", "paced_callbacks",
                            "delivery_us", "summary", "missed", "late", "invalid", "passed"});
    A2CalibrationCell cell;
    cell.host = {.sample_rate = positive_u32(value, "host_sample_rate"),
                 .block_size = positive_u32(value, "host_block_size"),
                 .instances = positive_u32(value, "instances")};
    cell.paced_callbacks = number(value, "paced_callbacks");

    // Every paced quantum, as [microseconds, count] in rising order. Times are
    // rounded up, so the record never looks faster than the measurement.
    const auto samples = value["delivery_us"];
    // A failed cell can end before its first quantum counts. It then has none.
    cell.passed = boolean(value, "passed");
    require(samples.isArray() && (samples.size() != 0 || !cell.passed));
    std::vector<std::pair<std::uint64_t, std::uint64_t>> counts;
    counts.reserve(samples.size());
    for (std::uint32_t i = 0; i < samples.size(); ++i) {
        const auto entry = samples[i];
        require(entry.isArray() && entry.size() == 2 && entry[0].isInt64() && entry[1].isInt64());
        const auto time = entry[0].getInt64(), count = entry[1].getInt64();
        require(time > 0 && count > 0 && count <= std::numeric_limits<std::uint32_t>::max());
        require(counts.empty() || static_cast<std::uint64_t>(time) > counts.back().first);
        counts.emplace_back(time, count);
        cell.paced_quanta += static_cast<std::uint64_t>(count);
    }
    cell.worst_us = counts.empty() ? 0 : counts.back().first;

    // Nearest rank: the smallest time that covers this share of the quanta.
    const auto percentile = [&](std::uint64_t percent) {
        const auto rank =
            cell.paced_quanta / 100 * percent + (cell.paced_quanta % 100 * percent + 99) / 100;
        std::uint64_t seen = 0;
        for (const auto& [time, count] : counts)
            if ((seen += count) >= rank)
                return time;
        return cell.worst_us;
    };
    const auto summary = value["summary"];
    require_members(summary, {"quanta", "worst_us", "p95_us", "p99_us"});
    require(number(summary, "quanta") == cell.paced_quanta &&
            number(summary, "worst_us") == cell.worst_us &&
            number(summary, "p95_us") == percentile(95) &&
            number(summary, "p99_us") == percentile(99));

    const auto missed = number(value, "missed");
    const auto late = number(value, "late");
    const auto invalid = number(value, "invalid");
    // A cell may fail for a cause that is not counted here, never pass with one.
    require(!cell.passed || (missed == 0 && late == 0 && invalid == 0));
    return cell;
}

A2CalibrationRecord read_record(const ValueView& root, bool& synthetic) {
    require_members(root, {"schema", "schema_version", "synthetic", "measured_at", "sdk", "machine",
                           "gpu", "model", "cells"});
    require(text(root, "schema") == kSchema && number(root, "schema_version") == kSchemaVersion);
    synthetic = boolean(root, "synthetic");
    (void)text(root, "measured_at"); // information only

    A2CalibrationRecord record;
    auto& target = record.target;
    const auto sdk = root["sdk"];
    require_members(sdk, {"revision", "modified", "dawn_revision", "a2_program_sha256"});
    target.sdk_revision = hex(sdk, "revision", 40);
    target.sdk_modified = boolean(sdk, "modified");
    target.dawn_revision = hex(sdk, "dawn_revision", 40);
    target.program_sha256 = hex(sdk, "a2_program_sha256", 64);

    const auto machine = root["machine"];
    require_members(machine, {"hardware_model", "macos_build"});
    target.hardware_model = text(machine, "hardware_model");
    target.macos_build = text(machine, "macos_build");

    // The registry ID ends at a restart. It is kept for reading by people and
    // is never compared.
    const auto gpu = root["gpu"];
    require_members(gpu, {"name", "vendor_id", "device_id", "native_device_id",
                          "native_authenticated", "registry_id"});
    target.gpu_name = text(gpu, "name");
    target.gpu_vendor_id = positive_u32(gpu, "vendor_id");
    target.gpu_device_id = number(gpu, "device_id");
    target.native_device_id = number(gpu, "native_device_id");
    target.native_authenticated = boolean(gpu, "native_authenticated");
    (void)text(gpu, "registry_id");

    const auto model = root["model"];
    require_members(model, {"kind", "sample_rate", "block_size", "slots"});
    const auto kind = text(model, "kind");
    require(kind == "lite" || kind == "full");
    target.kind = kind == "lite" ? A2RecordKind::Lite : A2RecordKind::Full;
    target.model_sample_rate = positive_u32(model, "sample_rate");
    target.model_block_size = positive_u32(model, "block_size");
    target.slots = positive_u32(model, "slots");

    const auto cells = root["cells"];
    require(cells.isArray() && cells.size() != 0 && cells.size() <= kMaximumCells);
    record.cells.reserve(cells.size());
    for (std::uint32_t i = 0; i < cells.size(); ++i) {
        const auto cell = read_cell(cells[i]);
        for (const auto& earlier : record.cells)
            require(!(earlier.host == cell.host));
        record.cells.push_back(cell);
    }
    return record;
}

// The adapter and the native runtime must report the same device ID. Zero is a
// match only when both of them, and the record, report none.
bool same_gpu(const A2CalibrationTarget& a, const A2CalibrationTarget& b) noexcept {
    return a.native_authenticated && b.native_authenticated && !b.gpu_name.empty() &&
           a.gpu_name == b.gpu_name && a.gpu_vendor_id == b.gpu_vendor_id &&
           a.gpu_device_id == b.gpu_device_id && a.native_device_id == b.native_device_id &&
           b.native_device_id == b.gpu_device_id;
}

} // namespace

A2CalibrationRead read_a2_calibration(std::string_view json,
                                      A2SyntheticRecords synthetic) noexcept {
    if (json.empty())
        return {};
    if (json.size() > kMaximumBytes || !single_shallow_object(json))
        return {.refusal = A2Refusal::UnreadableRecord};
    try {
        const auto document = choc::json::parse(json);
        bool made_up = false;
        auto record = read_record(document.getView(), made_up);
        if (made_up && synthetic != A2SyntheticRecords::Accept)
            return {.refusal = A2Refusal::SyntheticRecord};
        return {.record = std::make_shared<const A2CalibrationRecord>(std::move(record)),
                .refusal = A2Refusal::None};
    } catch (...) {
        return {.refusal = A2Refusal::UnreadableRecord};
    }
}

bool same_macos_for_a2(std::string_view measured, std::string_view running) noexcept {
    return !running.empty() && measured == running;
}

A2Refusal a2_calibration_refusal(const A2CalibrationRecord* record,
                                 const A2CalibrationTarget& running, const A2HostCell& cell,
                                 std::uint64_t time_available_ns,
                                 std::uint64_t* needed_ns) noexcept {
    if (record == nullptr)
        return A2Refusal::NoRecord;
    const auto& measured = record->target;
    // Before the build: another model also has another program hash.
    if (measured.kind != running.kind || measured.model_sample_rate != running.model_sample_rate ||
        measured.model_block_size != running.model_block_size || measured.slots != running.slots)
        return A2Refusal::WrongModelOrSlots;
    if (measured.sdk_modified || running.sdk_modified || !lower_hex(running.sdk_revision, 40) ||
        measured.sdk_revision != running.sdk_revision ||
        measured.program_sha256 != running.program_sha256)
        return A2Refusal::WrongSdkBuild;
    // A Dawn that does not know its revision reports nothing or zeros. That
    // matches no record, not even one with the same value.
    if (!lower_hex(running.dawn_revision, 40) ||
        running.dawn_revision.find_first_not_of('0') == std::string::npos ||
        measured.dawn_revision != running.dawn_revision)
        return A2Refusal::WrongDawnRevision;
    if (measured.hardware_model != running.hardware_model)
        return A2Refusal::WrongHardwareModel;
    if (!same_macos_for_a2(measured.macos_build, running.macos_build))
        return A2Refusal::WrongMacosBuild;

    // The measured count that covers this one with the fewest extra instances.
    const A2CalibrationCell* match = nullptr;
    // One instance alone can be slower than several, so every host rate also
    // needs its single-instance cells, whatever their buffer size.
    const auto alone = [&](const A2CalibrationCell& candidate) {
        return candidate.host.sample_rate == cell.sample_rate && candidate.host.instances == 1;
    };
    bool host_measured = false, alone_measured = false, failed = false;
    for (const auto& candidate : record->cells) {
        const bool same_host = candidate.host.sample_rate == cell.sample_rate &&
                               candidate.host.block_size == cell.block_size;
        alone_measured = alone_measured || alone(candidate);
        failed = failed || ((same_host || alone(candidate)) && !candidate.passed);
        if (!same_host)
            continue;
        host_measured = true;
        if (candidate.host.instances >= cell.instances &&
            (match == nullptr || candidate.host.instances < match->host.instances))
            match = &candidate;
    }
    if (!host_measured || !alone_measured || cell.instances == 0)
        return A2Refusal::HostCellNotMeasured;
    if (match == nullptr)
        return A2Refusal::MoreInstancesThanMeasured;
    // First, because a failed cell ends early and has too few samples as well.
    if (failed)
        return A2Refusal::FailedCell;
    std::uint64_t worst_us = 0;
    for (const auto& used : record->cells) {
        if (&used != match && !alone(used))
            continue;
        if (used.paced_callbacks < kA2MinimumPacedCallbacks ||
            used.paced_quanta / used.host.instances < kA2MinimumPacedQuanta)
            return A2Refusal::TooFewSamples;
        worst_us = std::max(worst_us, used.worst_us);
    }
    if (time_available_ns == 0)
        return A2Refusal::NoCallbackTiming;
    // needed = worst * 1000 ns * (100 + reserve) / 100
    constexpr auto kScale = 10 * (100 + kA2ReservePercent);
    if (worst_us > time_available_ns / kScale)
        return A2Refusal::DeadlineTooTight;
    if (!same_gpu(measured, running))
        return A2Refusal::WrongGpu;
    if (needed_ns != nullptr)
        *needed_ns = worst_us * kScale;
    return A2Refusal::None;
}

} // namespace pulp::gpu_audio::detail

namespace pulp::gpu_audio {

GpuA2CalibrationResult read_gpu_a2_calibration(std::span<const std::byte> json) noexcept {
    auto read =
        detail::read_a2_calibration({reinterpret_cast<const char*>(json.data()), json.size()});
    if (!read.record)
        return {.refusal = read.refusal};
    try {
        return {.calibration = std::make_shared<const GpuA2Calibration>(std::move(read.record)),
                .refusal = GpuA2Refusal::None};
    } catch (...) {
        return {.refusal = GpuA2Refusal::UnreadableRecord};
    }
}

const char* gpu_a2_refusal_name(GpuA2Refusal refusal) noexcept {
    switch (refusal) {
    case GpuA2Refusal::None:
        return "none";
    case GpuA2Refusal::NoRecord:
        return "no_record";
    case GpuA2Refusal::UnreadableRecord:
        return "unreadable_record";
    case GpuA2Refusal::SyntheticRecord:
        return "synthetic_record";
    case GpuA2Refusal::WrongModelOrSlots:
        return "wrong_model_or_slots";
    case GpuA2Refusal::WrongSdkBuild:
        return "wrong_sdk_build";
    case GpuA2Refusal::WrongDawnRevision:
        return "wrong_dawn_revision";
    case GpuA2Refusal::WrongHardwareModel:
        return "wrong_hardware_model";
    case GpuA2Refusal::WrongMacosBuild:
        return "wrong_macos_build";
    case GpuA2Refusal::HostCellNotMeasured:
        return "host_cell_not_measured";
    case GpuA2Refusal::MoreInstancesThanMeasured:
        return "more_instances_than_measured";
    case GpuA2Refusal::TooFewSamples:
        return "too_few_samples";
    case GpuA2Refusal::FailedCell:
        return "failed_cell";
    case GpuA2Refusal::NoCallbackTiming:
        return "no_callback_timing";
    case GpuA2Refusal::DeadlineTooTight:
        return "deadline_too_tight";
    case GpuA2Refusal::WrongGpu:
        return "wrong_gpu";
    case GpuA2Refusal::ProviderUnavailable:
        return "provider_unavailable";
    case GpuA2Refusal::ProviderDisabled:
        return "provider_disabled";
    case GpuA2Refusal::DeadlineMissed:
        return "deadline_missed";
    case GpuA2Refusal::DeliveryStopped:
        return "delivery_stopped";
    case GpuA2Refusal::NotPrepared:
        return "not_prepared";
    case GpuA2Refusal::NoWorkerPriority:
        return "no_worker_priority";
    }
    return "unknown";
}

} // namespace pulp::gpu_audio
