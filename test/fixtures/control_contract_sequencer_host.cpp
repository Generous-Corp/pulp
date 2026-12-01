// A Standalone control host on the contract composition that also installs a
// sequencer state channel and a prepared master transport, so a broker can
// drive dev.pulp.sequencer/state.edit@1 and the transport loop operations
// through the same installed host the canonical Standalone uses.
//
// Diagnostics read drains the channel's command FIFO the way an engine thread
// would and reports the last command it popped, so a test can see that an
// accepted edit reached the engine side rather than trusting the receipt.

#include <pulp/format/headless.hpp>
#include <pulp/inspect/control_standalone_host.hpp>
#include <pulp/playback/transport.hpp>
#include <pulp/state/sequencer_state_channel.hpp>
#include <pulp/timebase/compiled_tempo_map.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

std::atomic<bool> stopping{false};

void request_stop(int) {
    stopping.store(true, std::memory_order_relaxed);
}

class ContractSequencerProcessor final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        return {.name = "Pulp Control Contract Sequencer Host",
                .manufacturer = "Pulp",
                .bundle_id = "dev.pulp.control-contract-sequencer-host",
                .version = "1.0.0",
                .output_buses = {{"Output", 2}}};
    }

    void define_parameters(pulp::state::StateStore& store) override {
        store.add_parameter(
            {.id = 1, .name = "Level", .range = {.min = 0.0f, .max = 1.0f, .default_value = 0.5f}});
    }

    void prepare(const pulp::format::PrepareContext&) override {}

    void process(pulp::audio::BufferView<float>& output,
                 const pulp::audio::BufferView<const float>&, pulp::midi::MidiBuffer&,
                 pulp::midi::MidiBuffer&, const pulp::format::ProcessContext&) override {
        output.clear();
    }
};

struct SequencerFixture {
    std::shared_ptr<pulp::state::SequencerStateChannel> channel =
        std::make_shared<pulp::state::SequencerStateChannel>();
    std::optional<pulp::timebase::CompiledTempoMap> tempo_map;
    pulp::playback::MasterTransport transport;
    bool transport_ready = false;
    std::string last_command = "none";
    std::uint64_t popped = 0;

    SequencerFixture() {
        const std::array points{pulp::timebase::TempoPoint{{0}, 120.0}};
        auto compiled = pulp::timebase::CompiledTempoMap::compile(
            points, pulp::timebase::RationalRate{48'000, 1});
        if (!compiled)
            return;
        tempo_map.emplace(std::move(compiled).value());
        pulp::playback::MasterTransportConfig config;
        config.max_buffer_size = 512;
        transport_ready =
            transport.prepare(*tempo_map, config) == pulp::playback::TransportError::None;
    }

    // Single audio-side consumer: only the diagnostics callback pops.
    std::string drain() {
        while (auto command = channel->audio_try_pop_command()) {
            ++popped;
            if (command->kind == pulp::state::StepEditKind::SetCell) {
                const auto& cell = command->payload.set_cell;
                last_command = "set-cell pattern=" + std::to_string(cell.pattern) +
                               " lane=" + std::to_string(cell.lane) +
                               " step=" + std::to_string(cell.step) +
                               " velocity=" + std::to_string(cell.cell.velocity);
            } else {
                last_command = "other";
            }
        }
        return "popped=" + std::to_string(popped) + ", last=" + last_command;
    }
};

SequencerFixture& fixture() {
    static SequencerFixture instance;
    return instance;
}

pulp::inspect::detail::StandaloneControlAuthorHooks
contract_sequencer_hooks(pulp::format::Processor&) {
    return {
        .diagnostics =
            [] {
                return std::vector<pulp::inspect::ControlDiagnosticItem>{
                    {.id = "fixture.sequencer-engine",
                     .severity = pulp::inspect::ControlDiagnosticSeverity::Info,
                     .message = fixture().drain()}};
            },
        .sequencer_transport = []() -> pulp::playback::MasterTransport* {
            return fixture().transport_ready ? &fixture().transport : nullptr;
        },
    };
}

std::shared_ptr<pulp::state::SequencerStateChannel>
contract_sequencer_channel(pulp::format::Processor&) {
    return fixture().channel;
}

std::unique_ptr<pulp::format::Processor> create_processor() {
    return std::make_unique<ContractSequencerProcessor>();
}

std::shared_ptr<pulp::inspect::RuntimeEvaluator>
unused_runtime_evaluator(pulp::format::Processor&, pulp::format::ViewBridge&) {
    return {};
}

} // namespace

int main() {
    // The contract composition has no runtime evaluation, so it refuses the
    // factory rather than holding one it will never call.
    if (pulp::inspect::detail::install_standalone_runtime_evaluator_factory(
            &unused_runtime_evaluator))
        return 67;
    if (!fixture().transport_ready ||
        !pulp::inspect::detail::install_standalone_control_author_hooks_factory(
            &contract_sequencer_hooks) ||
        !pulp::inspect::detail::install_standalone_sequencer_state_channel_factory(
            &contract_sequencer_channel))
        return 66;
    pulp::format::HeadlessHost app(&create_processor);
    if (!app.valid() || app.processor() == nullptr)
        return 64;
    std::signal(SIGINT, request_stop);
    std::signal(SIGTERM, request_stop);
    auto control = pulp::inspect::make_control_standalone_host();
    if (!control || !control->start(*app.processor(), app.state()))
        return 65;
    // unbounded-wait: allow a host process runs until the broker signals it to stop or its control host ends
    while (!stopping.load(std::memory_order_relaxed) && control->ready()) {
        control->poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    control->stop();
    return 0;
}
