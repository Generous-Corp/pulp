#include "cmd_audio_plugin_common.hpp"
#include "cmd_audio_render_step.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <choc/text/choc_JSON.h>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <numeric>
#include <pulp/audio/audio_file.hpp>
#include <pulp/bench/worker.hpp>
#include <pulp/events/message_loop_integration.hpp>
#include <pulp/host/plugin_slot.hpp>
#include <pulp/runtime/crypto.hpp>
#include <stdexcept>
#include <thread>
#ifndef _WIN32
#include <sys/resource.h>
#endif

namespace pulp::bench {
#ifdef PULP_BENCH_MACOS_GATE
void capture_macos_gate(GateReading& reading);
#endif

namespace {
using Clock = std::chrono::steady_clock;
using Value = choc::value::Value;
using View = choc::value::ValueView;
using namespace pulp::cli;

std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error("cannot read " + path);
    in.seekg(0, std::ios::end);
    const auto size = in.tellg();
    if (size < 0 || size > 64 * 1024 * 1024)
        throw std::runtime_error("worker input exceeds 64 MiB");
    in.seekg(0);
    return {std::istreambuf_iterator<char>(in), {}};
}
std::int64_t integer(const View& value) {
    if (value.isInt32())
        return value.getInt32();
    if (value.isInt64())
        return value.getInt64();
    throw std::runtime_error("stimulus integer expected");
}
int channels(const View& value) {
    const auto count = integer(value);
    if (count < 0 || count > 64)
        throw std::runtime_error("stimulus channel count out of range");
    return static_cast<int>(count);
}
std::string json(const View& value) {
    return choc::json::toString(value, false);
}
std::optional<double> process_cpu() {
#ifndef _WIN32
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0)
        return usage.ru_utime.tv_sec + usage.ru_utime.tv_usec * 1e-6 + usage.ru_stime.tv_sec +
               usage.ru_stime.tv_usec * 1e-6;
#endif
    return {};
}
double percentile(std::vector<double> values, double fraction) {
    std::sort(values.begin(), values.end());
    return values[static_cast<std::size_t>(std::ceil(fraction * values.size())) - 1];
}
void spin_for(double ns) {
    const auto end = Clock::now() + std::chrono::nanoseconds(static_cast<long long>(ns));
    while (Clock::now() < end)
        std::atomic_signal_fence(std::memory_order_seq_cst);
}
void append_u64(std::vector<std::uint8_t>& bytes, std::uint64_t value) {
    for (int i = 0; i < 8; ++i)
        bytes.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}
struct Stimulus {
    int inputs = 2, outputs = 2;
    std::uint64_t frames = 0;
    audio::Buffer<float> input;
    std::vector<std::pair<std::uint32_t, float>> parameters;
};
Stimulus stimulus(const Plan& plan, Config config) {
    Stimulus result;
    // Keep the implicit five-second signal inside the worker's bounded sample
    // budget even for large host blocks. Explicit stimulus frame counts remain
    // subject to the strict dimensions check below.
    constexpr std::uint64_t kMaxSamples = 32'000'000;
    const auto max_default_frames =
        kMaxSamples / static_cast<std::uint64_t>(result.inputs + result.outputs);
    result.frames = std::min<std::uint64_t>(
        std::max<std::uint64_t>(config.rate * 5ULL, config.block * 10000ULL),
        std::min<std::uint64_t>(16'000'000, max_default_frames));
    Value document = choc::value::createObject("");
    if (!plan.stimulus.empty()) {
        document = choc::json::parse(read_file(plan.stimulus));
        if (!document.isObject())
            throw std::runtime_error("stimulus must be an object");
        if (document.hasObjectMember("input_channels"))
            result.inputs = channels(document["input_channels"]);
        if (document.hasObjectMember("output_channels"))
            result.outputs = channels(document["output_channels"]);
        if (document.hasObjectMember("frames")) {
            const auto n = integer(document["frames"]);
            if (n <= 0)
                throw std::runtime_error("stimulus frames must be positive");
            result.frames = static_cast<std::uint64_t>(n);
        }
    }
    if (result.inputs < 0 || result.inputs > 64 || result.outputs < 1 || result.outputs > 64 ||
        result.frames > 16000000 || result.frames * (result.inputs + result.outputs) > 32000000)
        throw std::runtime_error("stimulus dimensions exceed worker limits");
    result.input.resize(static_cast<std::size_t>(result.inputs), result.frames);
    result.input.clear();
    if (document.hasObjectMember("input_wav")) {
        auto path = std::filesystem::path(std::string(document["input_wav"].getString()));
        if (path.is_relative())
            path = std::filesystem::path(plan.stimulus).parent_path() / path;
        const auto data = audio::read_audio_file(path.string());
        if (!data || data->sample_rate != static_cast<unsigned>(config.rate) ||
            data->num_frames() < result.frames ||
            data->channels.size() != static_cast<std::size_t>(result.inputs))
            throw std::runtime_error(
                "stimulus WAV must match rate, channels and requested frame count");
        for (int ch = 0; ch < result.inputs; ++ch)
            std::copy_n(data->channels[ch].begin(), result.frames,
                        result.input.channel(ch).begin());
    } else {
        // The same seeded mono signal is supplied on every input channel.
        std::uint64_t seed = plan.seed;
        for (std::size_t frame = 0; frame < result.frames; ++frame) {
            seed += 0x9e3779b97f4a7c15ULL;
            auto n = seed;
            n = (n ^ (n >> 30)) * 0xbf58476d1ce4e5b9ULL;
            n = (n ^ (n >> 27)) * 0x94d049bb133111ebULL;
            n ^= n >> 31;
            const float value = static_cast<float>(static_cast<double>(n >> 40) / 16777216.0 - .5);
            for (int ch = 0; ch < result.inputs; ++ch)
                result.input.channel(ch)[frame] = value;
        }
    }
    if (document.hasObjectMember("parameters")) {
        const auto values = document["parameters"];
        if (!values.isArray() || values.size() > 4096)
            throw std::runtime_error("invalid stimulus parameters");
        for (const auto p : values) {
            const auto id = integer(p["id"]);
            const double value =
                p["value"].getWithDefault<double>(std::numeric_limits<double>::quiet_NaN());
            if (id < 0 || id > std::numeric_limits<std::uint32_t>::max() || !std::isfinite(value))
                throw std::runtime_error("invalid stimulus parameter");
            result.parameters.emplace_back(static_cast<std::uint32_t>(id),
                                           static_cast<float>(value));
        }
    }
    return result;
}
struct SlotRelease {
    host::PluginSlot& slot;
    ~SlotRelease() {
        slot.release();
    }
};
} // namespace

bool worker_available() {
    return true;
}
WorkerResult execute_worker(const std::string& request_document) {
    WorkerResult result;
    try {
        std::string error;
        auto parsed = parse_request(request_document, error);
        if (!parsed)
            throw std::runtime_error(error);
        const auto& [plan, request] = *parsed;
        const auto metrics = metric_catalog(plan.suites);
        for (const auto& metric : metrics)
            result.samples.push_back({metric.id, {}, 0, "suite or counter unavailable"});
        const auto supported_suite = [](const std::string& suite) {
            // Memory needs a time series with the editor open and closed. A
            // single getrusage high-water mark cannot satisfy that contract.
            return suite == "cpu" || suite == "startup";
        };
        if (std::any_of(plan.suites.begin(), plan.suites.end(),
                        [&](const auto& suite) { return !supported_suite(suite); })) {
            result.exit_code = 3;
            result.reason =
                "worker supports CPU and startup suites only; memory needs a footprint series";
            return result;
        }
        if (request.control != "comparison" && request.control != "aa" &&
            request.control != "cpu" && request.control != "startup-delay" &&
            request.control != "memory")
            throw std::runtime_error("unsupported CPU control");
        const auto config = plan.configs[request.config];
        // Keep both control sides on the reference. Side B selects the wrapper
        // perturbation for planted controls, and the candidate only for A/B.
        const bool use_b = request.control == "comparison" && request.side == 'B';
        const std::string& bundle = use_b ? plan.b : plan.a;
        std::string format = plan.format;
        if (format.empty()) {
            const auto extension = std::filesystem::path(bundle).extension().string();
            format = extension == ".component" ? "au"
                     : extension == ".vst3"    ? "vst3"
                     : extension == ".clap"    ? "clap"
                                               : "";
        }
        const auto native_format = plugin_lab::parse_format(format);
        if (!native_format)
            throw std::runtime_error("cannot infer plugin format");
        if (plugin_lab::is_apple_audio_unit(*native_format)) {
            result.exit_code = 3;
            result.reason =
                "AU worker unavailable: host does not expose the exact loaded bundle identity";
            return result;
        }
        auto spec = stimulus(plan, config);
        auto info = plugin_lab::resolve_plugin_info(bundle, *native_format, "");
        const auto load_begin = Clock::now();
        auto slot = host::PluginSlot::load(info);
        if (!slot)
            throw std::runtime_error("plugin load failed");
        const auto load_ms =
            std::chrono::duration<double, std::milli>(Clock::now() - load_begin).count();
        SlotRelease release{*slot};
        const auto restart_baseline = slot->restart_request_count();
        const auto service_slot = [&] {
            std::array<host::PluginParameterEdit, 1> edits{};
            (void)slot->drain_parameter_edits(edits);
            if (slot->restart_request_count() != restart_baseline)
                throw std::runtime_error("plugin requested restart during benchmark");
        };
        slot->set_preferred_channel_layout(spec.inputs, spec.outputs);
        const auto& state_path = use_b ? plan.state_b : plan.state_a;
        if (!state_path.empty()) {
            const auto bytes = read_file(state_path);
            if (!slot->restore_state(std::vector<std::uint8_t>(bytes.begin(), bytes.end())))
                throw std::runtime_error("plugin state restore failed");
            result.state_hash = runtime::sha256_hex(bytes);
        }
        // Startup controls target the existing instantiate metric, which is the
        // measured prepare phase. Plant that phase directly so the control tests
        // the intended startup path instead of inflating every audio callback.
        const auto prepare_begin = Clock::now();
        if (request.control == "startup-delay" && request.side == 'B')
            spin_for(20'000'000.0);
        if (!slot->prepare(config.rate, config.block))
            throw std::runtime_error("plugin prepare failed");
        service_slot();
        const auto prepare_ms =
            std::chrono::duration<double, std::milli>(Clock::now() - prepare_begin).count();
        const auto parameters = slot->parameters();
        for (const auto [id, value] : spec.parameters) {
            const auto parameter = std::find_if(parameters.begin(), parameters.end(),
                                                [id](const auto& p) { return p.id == id; });
            if (parameter == parameters.end() || parameter->flags.read_only ||
                value < parameter->min_value || value > parameter->max_value)
                throw std::runtime_error("stimulus parameter is unavailable or out of range");
            slot->set_parameter(id, value);
        }
        if (slot->latency_query() == host::PluginSlot::LatencyQuery::Available)
            result.reported_latency = slot->latency_samples();
        audio::Buffer<float> warm_input(spec.inputs, config.block),
            warm_output(spec.outputs, config.block);
        warm_input.clear();
        warm_output.clear();
        midi::MidiBuffer midi_in, midi_out;
        state::ParameterEventQueue parameter_events;
        std::vector<double> calibration;
        const auto warm_calls = (config.rate + config.block - 1) / config.block;
        calibration.reserve(warm_calls);
        // This is the first completed plugin callback after load, state restore,
        // prepare, and parameter setup. Keep the report's established
        // startup.fresh.first_output metric while naming the local observation
        // after what was actually timed.
        std::optional<double> first_callback_ms;
        for (int i = 0; i < warm_calls; ++i) {
            const auto offset = (static_cast<std::uint64_t>(i) * config.block) % spec.frames;
            const auto available = std::min<std::uint64_t>(config.block, spec.frames - offset);
            warm_input.clear();
            for (int ch = 0; ch < spec.inputs; ++ch)
                std::copy_n(spec.input.channel(ch).begin() + offset, available,
                            warm_input.channel(ch).begin());
            auto out = warm_output.view();
            const auto in = static_cast<const audio::Buffer<float>&>(warm_input).view();
            const auto begin = Clock::now();
            slot->process(out, in, midi_in, midi_out, parameter_events, config.block);
            const auto callback_ms =
                std::chrono::duration<double, std::milli>(Clock::now() - load_begin).count();
            const auto callback_ns =
                std::chrono::duration<double, std::nano>(Clock::now() - begin).count();
            if (slot->process_status() != host::PluginSlot::ProcessStatus::ok)
                throw std::runtime_error("plugin process failed during warm-up");
            calibration.push_back(callback_ns);
            service_slot();
            if (!first_callback_ms)
                first_callback_ms = callback_ms;
            if (plugin_lab::is_apple_audio_unit(*native_format))
                events::MessageLoopIntegration::pump_main_loop_for(std::chrono::milliseconds(1));
        }
        const double plant_ns = request.control == "cpu" && request.side == 'B'
                                    ? percentile(calibration, .5) * 2 * plan.margin
                                    : 0;
        auto content = choc::value::createObject("");
        if (!plan.content_manifest.empty()) {
            const auto manifest = choc::json::parse(read_file(plan.content_manifest));
            content = manifest;
        }
        result.content_hashes_json = json(content);
        const auto calls = (spec.frames + config.block - 1) / config.block;
        std::vector<double> durations(calls);
        std::size_t index = 0;
        audio::Buffer<float> output;
        audio_render::StepStats stats;
        const auto cpu_before = process_cpu();
        const bool rendered = audio_render::render_blocks(
            {static_cast<unsigned>(spec.inputs), static_cast<unsigned>(spec.outputs),
             static_cast<unsigned>(config.block), spec.frames, static_cast<unsigned>(config.block)},
            static_cast<const audio::Buffer<float>&>(spec.input).view(), {}, output, stats,
            [&](auto& out, const auto& in, const auto& incoming, auto& outgoing, const auto& params,
                int n) {
                const auto start = Clock::now();
                slot->process(out, in, incoming, outgoing, params, n);
                if (plant_ns > 0)
                    spin_for(plant_ns);
                const auto duration =
                    std::chrono::duration<double, std::nano>(Clock::now() - start).count();
                if (slot->process_status() != host::PluginSlot::ProcessStatus::ok)
                    throw std::runtime_error("plugin process failed during render");
                service_slot();
                durations[index++] = duration;
                if (plugin_lab::is_apple_audio_unit(*native_format))
                    events::MessageLoopIntegration::pump_main_loop_for(
                        std::chrono::milliseconds(1));
            });
        const double wall_seconds = std::accumulate(durations.begin(), durations.end(), 0.0) * 1e-9;
        const auto cpu_after = process_cpu();
        if (!rendered || index == 0)
            throw std::runtime_error("render failed");
        const double audio_seconds = static_cast<double>(spec.frames) / config.rate;
        std::vector<std::uint8_t> pcm;
        pcm.reserve(24 + output.num_samples() * output.num_channels() * 4);
        append_u64(pcm, config.rate);
        append_u64(pcm, output.num_channels());
        append_u64(pcm, output.num_samples());
        double sum = 0;
        for (std::size_t frame = 0; frame < output.num_samples(); ++frame)
            for (std::size_t ch = 0; ch < output.num_channels(); ++ch) {
                const float value = output.channel(ch)[frame];
                if (!std::isfinite(value))
                    throw std::runtime_error("plugin produced non-finite audio");
                sum += static_cast<double>(value) * value;
                const auto bits = std::bit_cast<std::uint32_t>(value);
                for (int byte = 0; byte < 4; ++byte)
                    pcm.push_back(static_cast<std::uint8_t>(bits >> (byte * 8)));
            }
        result.output_hash = runtime::sha256_hex(pcm.data(), pcm.size());
        result.rms = std::sqrt(sum / (output.num_samples() * output.num_channels()));
        const auto set = [&](const std::string& name, std::optional<double> value,
                             const char* reason = "",
                             std::optional<std::uint64_t> sample_calls = std::nullopt) {
            auto found = std::find_if(result.samples.begin(), result.samples.end(),
                                      [&](const auto& s) { return s.metric == name; });
            if (found != result.samples.end())
                *found = {name, value, sample_calls.value_or(calls), reason};
        };
        set("cpu.call_median", percentile(durations, .5));
        set("cpu.call_p99", percentile(durations, .99));
        set("cpu.rtf", audio_seconds / wall_seconds);
        set("cpu.process",
            cpu_before && cpu_after ? std::optional((*cpu_after - *cpu_before) / audio_seconds)
                                    : std::nullopt,
            cpu_before && cpu_after ? "" : "process CPU counter unavailable");
        set("startup.fresh.load", load_ms, "", 1);
        set("startup.fresh.instantiate", prepare_ms, "", 1);
        set("startup.fresh.first_output", first_callback_ms, "", 1);
        auto fairness = choc::value::createObject("");
        const auto requested_layout =
            std::to_string(spec.inputs) + "-" + std::to_string(spec.outputs);
        fairness.setMember("bus_layout", Value{});
        fairness.setMember("channel_layout", Value{});
        fairness.setMember("requested_bus_layout", requested_layout);
        fairness.setMember("requested_channel_layout", requested_layout);
        fairness.setMember("negotiated_layout", "unavailable");
        fairness.setMember("startup_phase_descriptions",
                           "load=PluginSlot::load; instantiate=prepare phase including host setup; "
                           "first_output=elapsed load start to first completed callback");
        fairness.setMember(
            "startup_phase_limitations",
            "fresh lifecycle only; warm lifecycle unavailable; first_output includes state and "
            "parameter setup");
        fairness.setMember("plugin_type",
                           slot->info().category.empty() ? Value{} : Value(slot->info().category));
        fairness.setMember("format", format);
        fairness.setMember("sample_rate", config.rate);
        fairness.setMember("block_size", config.block);
        fairness.setMember("parameter_count", static_cast<int>(parameters.size()));
        fairness.setMember("parameter_readback",
                           "not measured; slot get_parameter may be host-cache backed");
        fairness.setMember("latency",
                           result.reported_latency ? Value(*result.reported_latency) : Value{});
        fairness.setMember("state", result.state_hash.empty() ? Value{} : Value(result.state_hash));
        result.fairness_json = json(fairness);
        result.environment_json = capture_environment();
        result.exit_code = 0;
        result.reason.clear();
    } catch (const std::exception& e) {
        result.reason = e.what();
    }
    return result;
}
GateReading capture_gate(const std::filesystem::path& volume) {
    GateReading reading;
    std::error_code error;
    const auto space = std::filesystem::space(volume, error);
    if (!error)
        reading.free_bytes = static_cast<double>(space.available);
#ifndef _WIN32
    double load = 0;
    if (getloadavg(&load, 1) == 1)
        reading.load = load;
#endif
#ifdef PULP_BENCH_MACOS_GATE
    capture_macos_gate(reading);
#endif
    return reading;
}
std::string capture_environment() {
    auto environment = choc::value::createObject("");
    environment.setMember("logical_cores", static_cast<int>(std::thread::hardware_concurrency()));
    environment.setMember("analysis_version", std::string(kAnalysisVersion));
    environment.setMember("worker_available", true);
#ifdef PULP_BENCH_MACOS_GATE
    environment.setMember("platform_probes",
                          std::string("macOS CoreGraphics, IOKit and Foundation"));
#else
    environment.setMember("platform_probes",
                          std::string("power, input-idle and thermal unavailable"));
#endif
    return json(environment);
}
} // namespace pulp::bench
