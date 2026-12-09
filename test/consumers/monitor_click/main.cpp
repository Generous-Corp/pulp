#include <pulp/host/mixer_routing.hpp>
#include <pulp/host/timeline_monitor_session.hpp>
#include <pulp/host/timeline_offline_graph.hpp>
#include <pulp/playback/program_compiler.hpp>
#include <pulp/timeline/model.hpp>

#include <array>
#include <chrono>
#include <memory>
#include <utility>

int main() {
    using namespace pulp;
    auto track = timeline::Track::create({10}, "empty", {});
    if (!track)
        return 1;
    auto sequence = timeline::Sequence::create({2}, "root", {}, {}, {std::move(track).value()});
    if (!sequence)
        return 2;
    auto project = timeline::Project::create(
        timeline::ProjectInput{{1}, "monitor", 20, {2}, {}, {std::move(sequence).value()}});
    if (!project)
        return 3;
    auto tempo = timebase::CompiledTempoMap::compile(std::array{timebase::TempoPoint{{0}, 120.0}},
                                                     {48'000, 1});
    auto meter = timebase::CompiledMeterMap::compile(timebase::MeterMap{});
    if (!tempo || !meter)
        return 4;
    playback::PlaybackProgramStore programs;
    playback::DeferredCompileExecutor executor;
    playback::PlaybackProgramCompiler compiler(programs, executor, std::chrono::microseconds(0));
    playback::ProgramCompileRequest request;
    request.project = std::make_shared<const timeline::Project>(std::move(project).value());
    request.sequence_id = {2};
    request.tempo_map =
        std::make_shared<const timebase::CompiledTempoMap>(std::move(tempo).value());
    request.sample_rate = {48'000, 1};
    request.document_revision = 1;
    request.dirty.all = true;
    if (!compiler.submit(std::move(request)))
        return 5;
    for (unsigned slice = 0; executor.pending_count() && slice < 1000; ++slice)
        executor.run_for(std::chrono::milliseconds(10), 4096);
    auto program = programs.read();
    if (!program || compiler.status().has_error)
        return 6;
    host::SignalGraph graph;
    const auto topology = host::build_device_free_timeline_graph(graph, *program, 2);
    host::TimelineGraphPlaybackBinding binding(graph, programs);
    if (!topology || !binding.prepare(*program, topology.routes, {}, 48'000, 64))
        return 7;
    host::TimelineMonitorSession session(binding, *program);
    if (!session.valid() || !session.prepare(meter.value(), 2, {.max_buffer_size = 64}))
        return 8;
    session.state().set_value(host::MonitorClickControls::kEnabled, 1.0f);
    if (!session.start({0}))
        return 9;
    audio::Buffer<float> program_audio(2, 64), monitor(2, 64);
    std::array<float, 64> silence{};
    const std::array<const float*, 2> inputs{silence.data(), silence.data()};
    const audio::BufferView<const float> input(inputs.data(), inputs.size(), silence.size());
    auto output = program_audio.view();
    auto live = monitor.view();
    if (!session.process(output, input, &live))
        return 10;
    if (output.channel(0)[0] != 0.0f || live.channel(0)[0] != 0.5f)
        return 11;
    return host::mixer_track_audible(false, false, false, false) &&
                   host::mixer_send_gain(0.5f, 0.5f, host::MixerSendTap::PostFader) == 0.25f
               ? 0
               : 12;
}
