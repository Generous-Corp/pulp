#pragma once

// Measures one A2 host cell at the host's real callback rate and writes the
// calibration record. The engine is an interface, so the public session's names
// appear only in the adapter that implements it.

#include "detail/a2_calibration_record.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace pulp::test::a2 {

inline constexpr std::uint32_t kModelRate = 48'000;
inline constexpr std::uint32_t kQuantumFrames = 128;

struct EngineFacts {
    gpu_audio::detail::A2CalibrationTarget target;
    std::string registry_id;
    // Both must hold for a measurement. A CPU provider or staged memory is a
    // different path from the one the product uses.
    bool real_gpu = false;
    bool imported_memory = false;
    friend bool operator==(const EngineFacts&, const EngineFacts&) = default;
};

struct Delivery {
    std::uint64_t sequence = 0;
    bool succeeded = false;
};

// One A2 stream. Sequences start at zero and have no gaps.
class Engine {
  public:
    virtual ~Engine() = default;
    virtual EngineFacts facts() const = 0;
    virtual bool submit(std::span<const float> input, std::uint64_t sequence,
                        std::uint64_t deadline_ns) = 0;
    virtual void service(std::uint64_t now_ns) = 0;
    virtual std::optional<Delivery> receive(std::span<float> output) = 0;
};

// The CPU model that every delivered quantum is compared with. One per stream.
class Reference {
  public:
    virtual ~Reference() = default;
    virtual void process(std::span<const float> input, std::span<float> output) = 0;
};

class Clock {
  public:
    virtual ~Clock() = default;
    virtual std::uint64_t now_ns() = 0;
    // Gives up the processor for a moment, far shorter than a callback.
    virtual void pause() = 0;
};

// Gives the calling thread the priority of GpuAudioTransport's worker outside a
// host audio workgroup. That thread submits and collects the blocks in a
// plug-in. A higher one would make the measurement look better than the product.
bool use_worker_priority();

class SteadyClock final : public Clock {
  public:
    std::uint64_t now_ns() override;
    void pause() override;
};

struct Stream {
    Engine* engine = nullptr;
    Reference* reference = nullptr;
};

struct CellPlan {
    std::uint32_t host_sample_rate = 48'000;
    std::uint32_t host_block_size = 128;
    std::uint32_t lead_quanta = 2;
    // Quanta per stream. Warm-up quanta must be correct, but their times are
    // reported apart and are not evidence.
    std::uint64_t warmup_quanta = 0;
    std::uint64_t measured_quanta = 0;
    float tolerance = 1e-4f;
    // The verdict stands after the first failure, so the rest only costs time.
    bool stop_on_failure = false;
};

// When one block was submitted, due and returned, from the first callback's
// start. The clock is read before the submission and after the delivery.
struct BlockTimes {
    std::uint32_t stream = 0;
    std::uint64_t sequence = 0;
    // The callback that submitted it: when it was scheduled, and when it ran.
    std::int64_t callback_scheduled_ns = 0;
    std::int64_t callback_started_ns = 0;
    std::int64_t submitted_ns = 0;
    std::int64_t due_ns = 0;
    std::optional<std::int64_t> returned_ns; // empty if refused or never returned
};

inline constexpr std::size_t kBlockTimes = 64;

// A delivery that was not the stream's next block. It ends the cell.
struct UnexpectedDelivery {
    std::uint32_t stream = 0;
    std::uint64_t sequence = 0;
    std::optional<std::uint64_t> expected; // empty if nothing was in flight
    std::int64_t returned_ns = 0;
};

struct CellMeasurement {
    // What every stream reported before and after the run.
    EngineFacts facts;
    gpu_audio::detail::A2HostCell host;
    std::uint64_t callbacks = 0; // that ran measured quanta
    std::map<std::uint64_t, std::uint64_t> delivery_us;
    std::uint64_t missed = 0; // never delivered, or refused
    // Delivered after its deadline by the clock, or needed by the very callback
    // that submitted it, which no engine can meet. `missed_blocks` in
    // GpuAudioStatus does not count this: a plugin still plays a result that came
    // late if the host was late too. Here that is a missed deadline.
    std::uint64_t late = 0;
    std::uint64_t invalid = 0; // wrong or non-finite samples, or out of order
    std::uint64_t warmup_worst_us = 0;
    std::uint64_t first_delivery_us = 0;
    std::uint64_t worst_submit_delay_us = 0; // callback start to submission
    float worst_residual = 0.0f;
    // The last blocks up to the first failure, oldest first. Empty if the cell
    // passed. For diagnosis only: no verdict or record reads it.
    std::vector<BlockTimes> failure_blocks;
    std::optional<UnexpectedDelivery> unexpected;
    // A stream took no further quantum, because its earlier ones were still
    // running. That is a miss, and it ends the cell.
    bool refused = false;
    // Set when the cell says nothing about this GPU's speed: it could not run, a
    // device was lost or changed, or a stream lost its order. No record then.
    std::string error;

    std::uint64_t quanta() const;
    std::uint64_t percentile_us(std::uint64_t percent) const;
    std::uint64_t worst_us() const;
    bool passed() const;
};

// When callback `index` starts, from the start of the run, and how many whole
// quanta the host has supplied once it has started. Whole-run arithmetic, so
// rounding never accumulates.
std::uint64_t callback_start_ns(const CellPlan&, std::uint64_t index);
std::uint64_t quanta_through(const CellPlan&, std::uint64_t index);

class CellResult;

// Runs every stream at once at the real callback rate. The quanta of one
// callback are submitted together, and each is due when the callback that takes
// it starts.
CellResult run_paced_cell(const CellPlan&, std::span<const Stream>, Clock&);

// A finished run, read-only. Only run_paced_cell makes one, so a record cannot
// name a device, a host shape or a count that was not measured.
class CellResult {
  public:
    const CellMeasurement* operator->() const {
        return &measured_;
    }

  private:
    friend CellResult run_paced_cell(const CellPlan&, std::span<const Stream>, Clock&);
    explicit CellResult(CellMeasurement measured) : measured_(std::move(measured)) {}
    CellMeasurement measured_;
};

// Back to back, with every slot kept full. It shows how much room there is. It
// says nothing about deadlines, so it is a type that write_record cannot take.
struct ThroughputResult {
    std::uint64_t quanta = 0; // correct ones, all streams together
    std::uint64_t failed = 0; // wrong, failed or never delivered
    std::uint64_t elapsed_ns = 0;
    // What every stream reported before and after the run.
    EngineFacts facts;
    std::string error;

    // Audio time produced per second of real time, for each stream.
    double times_realtime(std::uint32_t streams) const;
};
ThroughputResult run_back_to_back(std::span<const Stream>, std::uint64_t quanta_per_stream,
                                  std::uint32_t slots, float tolerance, Clock&);

struct RecordResult {
    std::string json; // empty when refused
    std::string refusal;
};

// `synthetic` is for tests of this file. A real record is refused unless every
// cell came from imported memory on an authenticated GPU and an unmodified SDK.
// Every cell must have been measured with exactly the facts given here.
RecordResult write_record(const EngineFacts&, std::span<const CellResult>,
                          const std::string& measured_at, bool synthetic = false);

// Everything a person needs to judge a run, including what the record leaves
// out. It is never read back and decides nothing.
struct ReportInput {
    EngineFacts facts;
    std::string model_sha256;
    std::vector<CellResult> cells;
    // Shown in the report as well, but never in the record.
    std::vector<CellResult> diagnostic;
    struct Throughput {
        std::uint32_t instances = 0;
        ThroughputResult result;
    };
    std::vector<Throughput> back_to_back;
};
std::string write_report(const ReportInput&);
// The record of a whole run. The back-to-back runs give it no evidence, but a
// GPU that failed in one of them, or changed, has not earned a record.
RecordResult write_record(const ReportInput&, const std::string& measured_at,
                          bool synthetic = false);

// Whether two paths name one file, also by a link or another spelling.
bool same_file(const std::string& a, const std::string& b);
// Replaces the file in one step, so a failed write keeps the old one.
bool save_file(const std::string& path, const std::string& text);
// Saves the report and the record, and only then runs `optional`, which may add
// cells to the report. Whatever happens in it, both files stay complete. Returns
// why there is no record, or nothing.
std::string save_results(ReportInput& report, const std::string& record_path,
                         const std::string& report_path, const std::string& measured_at,
                         const std::function<void()>& optional = {}, bool synthetic = false);

} // namespace pulp::test::a2
