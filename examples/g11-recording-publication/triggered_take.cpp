#include <pulp/audio/realtime_sample_recorder.hpp>
#include <pulp/audio/rolling_audio_capture_buffer.hpp>
#include <pulp/audio/sample_slot_bank.hpp>
#include <pulp/audio/sample_slot_materializer.hpp>
#include <pulp/audio/triggered_take.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/host/signal_graph_runtime.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <span>

namespace {

using namespace pulp::audio;

constexpr std::size_t kInputFrames = 40;
constexpr double kSampleRate = 48000.0;
constexpr TriggeredTakeConfig kConfig{
    .pre_roll_frames = 5,
    .quiet_frames = 4,
    .max_recorded_frames = 16,
};
constexpr auto kRequiredHistory = kConfig.pre_roll_frames + kConfig.max_recorded_frames;

struct ExpectedTake {
    std::size_t start;
    std::size_t end;
    TriggeredTakeEnd reason;
};

constexpr ExpectedTake kQuietStop{12, 28, TriggeredTakeEnd::kQuiet};
constexpr ExpectedTake kFrameLimit{12, 33, TriggeredTakeEnd::kFrameLimit};

using Source = std::array<std::array<float, kInputFrames>, 2>;

class TakeCapture {
  public:
    bool prepare(std::uint64_t history_frames) {
        return history_.prepare({
                   .num_channels = 2,
                   .max_frames = history_frames,
               }) &&
               history_.capacity_frames() >= kRequiredHistory && take_.arm(kConfig);
    }

    void process(BufferView<const float> source) noexcept {
        if (completed_)
            return;
        const auto left = source.channel(0);
        const auto right = source.channel(1);
        std::size_t consumed = 0;
        while (consumed < source.num_samples()) {
            const float peak_left = std::abs(left[consumed]);
            const float peak_right = std::abs(right[consumed]);
            ++consumed;
            completed_ = take_.process_frame({
                .onset = peak_left >= 0.5f || peak_right >= 0.5f,
                .quiet = peak_left <= 0.05f && peak_right <= 0.05f,
            });
            if (completed_)
                break;
        }
        history_.append(source.slice(0, consumed), consumed);
    }

    bool publish(SampleSlotBank& bank, ExpectedTake expected) const {
        const auto frames = expected.end - expected.start;
        if (!completed_ || completed_->frame_count() != frames ||
            completed_->pre_roll_frames != kConfig.pre_roll_frames ||
            completed_->end != expected.reason)
            return false;

        const auto snapshot = history_.snapshot_last(completed_->frame_count());
        if (!snapshot.valid || snapshot.start_frame != expected.start ||
            snapshot.end_frame != expected.end || snapshot.frame_count != frames)
            return false;

        RealtimeSampleRecorder recorder;
        if (!recorder.prepare(
                {.num_channels = 2, .max_frames = frames, .sample_rate = kSampleRate}) ||
            !recorder.materialize_snapshot_quiescent(history_, snapshot))
            return false;

        const float* scratch[2]{};
        return publish_completed_recording_to_slot(recorder, bank, std::span(scratch), 0);
    }

  private:
    RollingAudioCaptureBuffer history_;
    TriggeredTake take_;
    std::optional<TriggeredTakeResult> completed_;
};

class TakeNode final : public pulp::format::Processor {
  public:
    explicit TakeNode(TakeCapture& capture) : capture_(capture) {}

    pulp::format::PluginDescriptor descriptor() const override {
        return {.name = "Armed stereo recorder",
                .manufacturer = "Pulp",
                .bundle_id = "com.pulp.examples.triggered-take",
                .version = "1.0.0",
                .category = pulp::format::PluginCategory::Effect,
                .input_buses = {{"Input", 2}},
                .output_buses = {{"Output", 2}}};
    }

    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}

    void process(BufferView<float>& output, const BufferView<const float>& input,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        capture_.process(input);
        for (std::size_t channel = 0; channel < output.num_channels(); ++channel) {
            auto out = output.channel(channel);
            const auto in = input.channel(channel);
            for (std::size_t frame = 0; frame < out.size(); ++frame)
                out[frame] = in[frame];
        }
    }

  private:
    TakeCapture& capture_;
};

bool run_fixture(const Source& source, std::span<const std::size_t> blocks, bool routed,
                 ExpectedTake expected) {
    TakeCapture capture;
    if (!capture.prepare(kRequiredHistory))
        return false;
    pulp::host::SignalGraph graph;
    if (routed) {
        const auto input = graph.add_input_node(2, "input");
        const auto recorder =
            graph.add_processor_node(std::make_unique<TakeNode>(capture), "recorder");
        const auto output = graph.add_output_node(2, "output");
        if (!input || !recorder || !output || !graph.connect(input, 0, recorder, 0) ||
            !graph.connect(input, 1, recorder, 1) || !graph.connect(recorder, 0, output, 0) ||
            !graph.connect(recorder, 1, output, 1))
            return false;
        graph.set_limits({.max_nodes = 4,
                          .max_connections = 4,
                          .max_ports = 16,
                          .max_block_size = 32,
                          .max_estimated_work_units = 4096});
        if (!graph.prepare(kSampleRate, 32))
            return false;
    }

    const float* channels[]{source[0].data(), source[1].data()};
    const BufferView<const float> input(channels, 2, kInputFrames);
    Buffer<float> output(2, kInputFrames);
    auto output_view = output.view();
    std::size_t offset = 0;
    for (const auto block : blocks) {
        if (block > kInputFrames - offset)
            return false;
        auto block_input = input.slice(offset, block);
        if (routed) {
            auto block_output = output_view.slice(offset, block);
            graph.process(block_output, block_input, static_cast<int>(block));
        } else {
            capture.process(block_input);
        }
        offset += block;
    }

    SampleSlotBank bank;
    const auto frames = expected.end - expected.start;
    if (!bank.prepare(2, 2, frames) || !capture.publish(bank, expected))
        return false;
    const auto published = bank.read_published_view();
    if (!published.valid || published.num_frames != frames)
        return false;
    for (std::size_t channel = 0; channel < source.size(); ++channel) {
        const auto* samples = bank.channel_data(published, static_cast<std::uint32_t>(channel));
        if (!samples)
            return false;
        for (std::size_t frame = 0; frame < frames; ++frame) {
            if (samples[frame] != source[channel][expected.start + frame])
                return false;
        }
    }
    return true;
}

} // namespace

int main() {
    TakeCapture undersized;
    if (undersized.prepare(kRequiredHistory - 1)) {
        std::cerr << "armed with insufficient rolling history\n";
        return 1;
    }

    Source source{};
    for (std::size_t frame = 0; frame < kInputFrames; ++frame) {
        source[0][frame] = static_cast<float>(frame + 1) * 0.001f;
        source[1][frame] = -source[0][frame];
    }
    source[1][17] = 0.8f;
    source[1][18] = -0.4f;
    source[1][22] = 0.4f;
    source[1][23] = -0.4f;

    auto sustained = source;
    for (std::size_t frame = 18; frame < kInputFrames; ++frame)
        sustained[1][frame] = 0.1f + source[0][frame];

    constexpr std::array<std::size_t, 5> regular{8, 8, 8, 8, 8};
    constexpr std::array<std::size_t, 6> irregular{7, 10, 1, 9, 5, 8};
    for (const bool routed : {false, true}) {
        if (!run_fixture(source, regular, routed, kQuietStop) ||
            !run_fixture(source, irregular, routed, kQuietStop) ||
            !run_fixture(sustained, regular, routed, kFrameLimit) ||
            !run_fixture(sustained, irregular, routed, kFrameLimit)) {
            std::cerr << "could not publish the expected " << (routed ? "routed" : "direct")
                      << " take\n";
            return 1;
        }
    }
    std::cout << "published exact quiet-stop and frame-limit takes on direct and routed paths\n";
}
