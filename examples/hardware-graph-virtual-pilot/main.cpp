#include <pulp/audio/buffer.hpp>
#include <pulp/audio/loop_playback_cursor.hpp>
#include <pulp/audio/loop_reader.hpp>
#include <pulp/audio/realtime_sample_recorder.hpp>
#include <pulp/audio/sample_slot_bank.hpp>
#include <pulp/audio/sample_slot_materializer.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/host/signal_graph_runtime.hpp>
#include <pulp/midi/buffer.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using pulp::audio::Buffer;
using pulp::audio::BufferView;
using pulp::audio::LoopPlaybackCursor;
using pulp::audio::LoopPlaybackMode;
using pulp::audio::LoopReader;
using pulp::audio::LoopRegion;
using pulp::audio::publish_completed_recording_to_slot;
using pulp::audio::PublishedSampleView;
using pulp::audio::RealtimeSampleRecorder;
using pulp::audio::RealtimeSampleRecorderCommand;
using pulp::audio::RealtimeSampleRecorderCommandType;
using pulp::audio::RealtimeSampleRecorderConfig;
using pulp::audio::SampleSlotBank;

constexpr double kRate = 48'000.0;
constexpr std::size_t kFrames = 64;
constexpr int kMaxBlock = 64;
constexpr std::uint8_t kRouteChannel = 2;
constexpr std::uint8_t kNote = 60;
constexpr float kTolerance = 1.0e-5f;

void require(bool condition, std::string_view reason) {
    if (!condition)
        throw std::runtime_error(std::string(reason));
}

float oracle_left(std::size_t frame) {
    constexpr double frequency = 220.0;
    return static_cast<float>(0.25 * std::sin(2.0 * std::numbers::pi * frequency * frame / kRate));
}

float oracle_right(std::size_t frame) {
    constexpr double frequency = 220.0;
    return static_cast<float>(0.5 * std::cos(2.0 * std::numbers::pi * frequency * frame / kRate));
}

class VirtualResponder final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        return {.name = "Hardware graph virtual responder",
                .manufacturer = "Pulp",
                .bundle_id = "com.pulp.hardware-graph.virtual-responder",
                .version = "1.0.0",
                .category = pulp::format::PluginCategory::Instrument,
                .input_buses = {},
                .output_buses = {{"Stereo return", 2, false}},
                .accepts_midi = true};
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {
        frame_ = 0;
        active_ = false;
    }

    void process(BufferView<float>& output, const BufferView<const float>&,
                 pulp::midi::MidiBuffer& midi_in, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        for (const auto& event : midi_in) {
            if (event.channel() != kRouteChannel || event.note() != kNote)
                continue;
            if (event.is_note_on() && event.velocity() != 0)
                active_ = true;
            if (event.is_note_off() || (event.is_note_on() && event.velocity() == 0))
                active_ = false;
        }
        auto left = output.channel(0);
        auto right = output.channel(1);
        for (std::size_t i = 0; i < output.num_samples(); ++i, ++frame_) {
            left[i] = active_ ? oracle_left(frame_) : 0.0f;
            right[i] = active_ ? oracle_right(frame_) : 0.0f;
        }
    }

  private:
    std::size_t frame_ = 0;
    bool active_ = false;
};

class CaptureNode final : public pulp::format::Processor {
  public:
    explicit CaptureNode(RealtimeSampleRecorder& recorder) : recorder_(recorder) {}
    pulp::format::PluginDescriptor descriptor() const override {
        return {.name = "Hardware graph stereo capture",
                .manufacturer = "Pulp",
                .bundle_id = "com.pulp.hardware-graph.stereo-capture",
                .version = "1.0.0",
                .category = pulp::format::PluginCategory::Effect,
                .input_buses = {{"Stereo input", 2, false}},
                .output_buses = {{"Stereo output", 2, false}}};
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(BufferView<float>& output, const BufferView<const float>& input,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        recorder_.process(input, static_cast<std::uint32_t>(input.num_samples()));
        for (std::size_t channel = 0; channel < 2; ++channel)
            for (std::size_t frame = 0; frame < output.num_samples(); ++frame)
                output.channel(channel)[frame] = input.channel(channel)[frame];
    }

  private:
    RealtimeSampleRecorder& recorder_;
};

class ReplayNode final : public pulp::format::Processor {
  public:
    explicit ReplayNode(const SampleSlotBank& bank) : bank_(bank) {}
    pulp::format::PluginDescriptor descriptor() const override {
        return {.name = "Hardware graph replay",
                .manufacturer = "Pulp",
                .bundle_id = "com.pulp.hardware-graph.replay",
                .version = "1.0.0",
                .category = pulp::format::PluginCategory::Instrument,
                .input_buses = {},
                .output_buses = {{"Stereo replay", 2, false}}};
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {
        view_ = bank_.read_published_view();
        left_ = bank_.channel_data(view_, 0);
        right_ = bank_.channel_data(view_, 1);
        region_ = {.start_frame = 0,
                   .end_frame = view_.num_frames,
                   .source_sample_rate = view_.sample_rate,
                   .playback_mode = LoopPlaybackMode::OneShot,
                   .interpolation = pulp::audio::LoopInterpolationMode::None};
        ready_ = view_.valid && left_ != nullptr && right_ != nullptr &&
                 cursor_.set_region(region_, view_.num_frames);
        cursor_.start();
    }
    void process(BufferView<float>& output, const BufferView<const float>&, pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&, const pulp::format::ProcessContext&) override {
        for (std::size_t frame = 0; frame < output.num_samples(); ++frame) {
            const auto position = ready_ ? static_cast<std::size_t>(cursor_.position()) : 0;
            output.channel(0)[frame] = ready_ ? left_[position] : 0.0f;
            output.channel(1)[frame] = ready_ ? right_[position] : 0.0f;
            if (ready_ && cursor_.active())
                cursor_.advance();
        }
    }

  private:
    const SampleSlotBank& bank_;
    PublishedSampleView view_{};
    const float* left_ = nullptr;
    const float* right_ = nullptr;
    LoopRegion region_{};
    LoopPlaybackCursor cursor_;
    bool ready_ = false;
};

struct CaptureResult {
    std::array<std::vector<float>, 2> audio;
};

CaptureResult capture(std::span<const int> blocks, bool wrong_route) {
    RealtimeSampleRecorder recorder;
    require(recorder.prepare(RealtimeSampleRecorderConfig{2, kFrames, kRate}), "recorder prepare");
    RealtimeSampleRecorderCommand start;
    start.sequence_id = 1;
    start.type = RealtimeSampleRecorderCommandType::Start;
    start.max_frames = kFrames;
    require(recorder.enqueue_command(start), "recorder start");

    pulp::host::SignalGraph graph;
    const auto responder =
        graph.add_processor_node(std::make_unique<VirtualResponder>(), "virtual responder");
    const auto capture_node =
        graph.add_processor_node(std::make_unique<CaptureNode>(recorder), "stereo capture");
    const auto midi = graph.add_midi_input_node("exact MIDI route");
    const auto output = graph.add_output_node(2, "stereo return");
    require(responder && capture_node && midi && output &&
                graph.connect(responder, 0, capture_node, 0) &&
                graph.connect(responder, 1, capture_node, 1) &&
                graph.connect(capture_node, 0, output, 0) &&
                graph.connect(capture_node, 1, output, 1) && graph.connect_midi(midi, responder),
            "graph route");
    graph.set_limits({.max_nodes = 8,
                      .max_connections = 8,
                      .max_ports = 12,
                      .max_block_size = kMaxBlock,
                      .max_estimated_work_units = 8192});
    require(graph.prepare(kRate, kMaxBlock), "graph prepare");

    pulp::midi::MidiBuffer notes;
    notes.reserve(1);
    notes.add(pulp::midi::MidiEvent::note_on(wrong_route ? 1 : kRouteChannel, kNote, 127));
    require(graph.inject_midi(midi, notes), "MIDI injection");

    CaptureResult result;
    for (auto& channel : result.audio)
        channel.reserve(kFrames);
    std::size_t frame = 0;
    const float* no_input[] = {nullptr};
    for (const int block : blocks) {
        Buffer<float> output_buffer(2, static_cast<std::size_t>(block));
        BufferView<const float> empty_input(no_input, 0, static_cast<std::size_t>(block));
        auto output_view = output_buffer.view();
        graph.process(output_view, empty_input, block);
        for (std::size_t channel = 0; channel < 2; ++channel)
            result.audio[channel].insert(result.audio[channel].end(),
                                         output_buffer.channel(channel).begin(),
                                         output_buffer.channel(channel).end());
        frame += static_cast<std::size_t>(block);
    }
    if (!(frame == kFrames &&
          recorder.state() == pulp::audio::RealtimeSampleRecorderState::Completed)) {
        std::cerr << "capture state=" << static_cast<int>(recorder.state()) << " frames=" << frame
                  << " recorded=" << recorder.frames_recorded() << '\n';
        throw std::runtime_error("capture completion");
    }
    return result;
}

void verify_oracle(const CaptureResult& result, bool expect_signal) {
    bool signal = false;
    for (std::size_t frame = 0; frame < kFrames; ++frame) {
        const float left = expect_signal ? oracle_left(frame) : 0.0f;
        const float right = expect_signal ? oracle_right(frame) : 0.0f;
        require(std::abs(result.audio[0][frame] - left) <= kTolerance &&
                    std::abs(result.audio[1][frame] - right) <= kTolerance,
                "stereo oracle");
        signal = signal || std::abs(result.audio[0][frame]) > kTolerance ||
                 std::abs(result.audio[1][frame]) > kTolerance;
    }
    require(signal == expect_signal, "route signal presence");
}

void publish_and_replay(const CaptureResult& capture_result) {
    SampleSlotBank bank;
    require(bank.prepare(1, 2, kFrames), "slot bank prepare");
    RealtimeSampleRecorder recorder;
    require(recorder.prepare(RealtimeSampleRecorderConfig{2, kFrames, kRate}),
            "publish recorder prepare");
    RealtimeSampleRecorderCommand start;
    start.type = RealtimeSampleRecorderCommandType::Start;
    start.sequence_id = 1;
    start.max_frames = kFrames;
    require(recorder.enqueue_command(start), "publish recorder start");
    for (std::size_t offset = 0; offset < kFrames; offset += kMaxBlock) {
        const std::size_t count = std::min<std::size_t>(kMaxBlock, kFrames - offset);
        const float* channels[] = {capture_result.audio[0].data() + offset,
                                   capture_result.audio[1].data() + offset};
        recorder.process(BufferView<const float>(channels, 2, count),
                         static_cast<std::uint32_t>(count));
    }
    const float* scratch[] = {nullptr, nullptr};
    require(publish_completed_recording_to_slot(recorder, bank, std::span(scratch), 0),
            "slot publication");

    pulp::host::SignalGraph graph;
    const auto replay =
        graph.add_processor_node(std::make_unique<ReplayNode>(bank), "published replay");
    const auto output = graph.add_output_node(2, "replay output");
    require(replay && output && graph.connect(replay, 0, output, 0) &&
                graph.connect(replay, 1, output, 1),
            "replay route");
    graph.set_limits({.max_nodes = 4,
                      .max_connections = 4,
                      .max_ports = 8,
                      .max_block_size = kMaxBlock,
                      .max_estimated_work_units = 4096});
    require(graph.prepare(kRate, kMaxBlock), "replay prepare");
    std::array<std::vector<float>, 2> rendered;
    const float* no_input[] = {nullptr};
    for (int block : {17, 47}) {
        Buffer<float> out(2, static_cast<std::size_t>(block));
        BufferView<const float> empty(no_input, 0, static_cast<std::size_t>(block));
        auto out_view = out.view();
        graph.process(out_view, empty, block);
        for (std::size_t channel = 0; channel < 2; ++channel)
            rendered[channel].insert(rendered[channel].end(), out.channel(channel).begin(),
                                     out.channel(channel).end());
    }
    require(rendered[0].size() == kFrames, "replay frame count");
    for (std::size_t frame = 0; frame < kFrames; ++frame)
        require(std::abs(rendered[0][frame] - capture_result.audio[0][frame]) <= kTolerance &&
                    std::abs(rendered[1][frame] - capture_result.audio[1][frame]) <= kTolerance,
                "replay oracle");
}
} // namespace

int main(int argc, char** argv) {
    const bool wrong_route = argc == 2 && std::string_view(argv[1]) == "--planted-wrong-route";
    try {
        const std::array<int, 2> regular{32, 32};
        const std::array<int, 2> irregular{17, 47};
        const auto first = capture(regular, wrong_route);
        const auto second = capture(irregular, wrong_route);
        verify_oracle(first, !wrong_route);
        verify_oracle(second, !wrong_route);
        if (!wrong_route) {
            require(first.audio == second.audio, "callback partition agreement");
            publish_and_replay(first);
            std::cout << "HARDWARE PILOT passed: exact MIDI -> virtual responder -> stereo capture "
                         "-> slot replay\n";
        } else {
            std::cout << "HARDWARE PILOT planted defect detected: wrong-route\n";
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "HARDWARE PILOT failure: " << error.what() << '\n';
        return 1;
    }
}
