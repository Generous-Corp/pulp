#ifdef PULP_MONITOR_CLICK_PROOF_HOST

#include <pulp/audio/buffer.hpp>
#include <pulp/host/timeline_monitor_session.hpp>
#include <pulp/host/timeline_offline_graph.hpp>
#include <pulp/inspect/control_host_preflight.hpp>
#include <pulp/inspect/control_installed_host.hpp>
#include <pulp/inspect/control_main_thread_executor.hpp>
#include <pulp/inspect/control_state_read_executor.hpp>
#include <pulp/inspect/control_state_write_executor.hpp>
#include <pulp/inspect/control_timeline_monitor_executor.hpp>
#include <pulp/inspect/trace_inspector.hpp>
#include <pulp/playback/program_compiler.hpp>
#include <pulp/timeline/model.hpp>

#include <choc/text/choc_JSON.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace pulp;
using namespace pulp::inspect;
using namespace std::chrono_literals;

[[gnu::used]] const volatile char kImplementationMarkers[] =
    "PULP_INSPECT_SHIPPING_MANIFEST_V1\0"
    "PULP_INSPECT_CAPABILITY_SESSION_DESCRIBE_V1\0"
    "PULP_INSPECT_CAPABILITY_SESSION_CONTROL_V1\0"
    "PULP_INSPECT_CAPABILITY_STATE_READ_V1\0"
    "PULP_INSPECT_CAPABILITY_STATE_WRITE_V1";

bool write_json(const std::filesystem::path& path, std::string_view json) {
    auto temporary = path;
    temporary += ".tmp";
    if (!(std::ofstream(temporary) << json))
        return false;
    std::error_code error;
    std::filesystem::rename(temporary, path, error);
    return !error;
}

class MainQueue {
  public:
    bool post(std::function<void()> task) {
        std::lock_guard lock(mutex_);
        if (!task || tasks_.size() >= 64)
            return false;
        tasks_.push_back(std::move(task));
        return true;
    }

    void pump() {
        std::function<void()> task;
        {
            std::lock_guard lock(mutex_);
            if (tasks_.empty())
                return;
            task = std::move(tasks_.front());
            tasks_.pop_front();
        }
        task();
    }

  private:
    std::mutex mutex_;
    std::deque<std::function<void()>> tasks_;
};

class MonitorClickProof {
  public:
    bool prepare() {
        const std::array tempo_points{timebase::TempoPoint{{0}, 120.0}};
        auto tempo = timebase::CompiledTempoMap::compile(tempo_points, {48'000, 1});
        const std::array meter_points{timebase::MeterPoint{{0}, {4, 4}}};
        auto meter = timebase::CompiledMeterMap::compile(meter_points);
        auto sequence = timeline::Sequence::create({2}, "root", std::nullopt, std::nullopt,
                                                   std::vector<timeline::Track>{});
        if (!tempo || !meter || !sequence)
            return false;
        meter_.emplace(std::move(meter).value());
        auto project = timeline::Project::create(timeline::ProjectInput{
            {1}, "Monitor click", 3, {2}, {}, {std::move(sequence).value()}});
        auto assets = playback::DecodedAudioAssetPool::create({});
        if (!project || !assets)
            return false;
        if (!compiler_.submit({
                .project = std::make_shared<const timeline::Project>(std::move(project).value()),
                .sequence_id = {2},
                .tempo_map =
                    std::make_shared<const timebase::CompiledTempoMap>(std::move(tempo).value()),
                .sample_rate = {48'000, 1},
                .document_revision = 1,
                .dirty = {.all = true},
                .audio_assets = std::move(assets).value(),
            }))
            return false;
        executor_.run_for(1s, 4096);
        program_.emplace(programs_.read());
        if (!*program_)
            return false;
        const auto topology = host::build_device_free_timeline_graph(graph_, **program_, 1);
        if (!topology || !binding_.prepare(**program_, topology.routes, {.audio_channels = 1},
                                           48'000.0, kFrames))
            return false;
        session_.emplace(binding_, **program_);
        return session_->valid() && session_->prepare(*meter_, 1, {.max_buffer_size = kFrames});
    }

    state::StateStore& state() {
        return session_->state();
    }
    host::TimelineMonitorSession& session() {
        return *session_;
    }

    bool capture(const std::filesystem::path& directory) {
        const auto generation = state().state_generation();
        if (generation == captured_generation_)
            return true;
        if (!session_->start({0}))
            return false;
        auto program = program_audio_.view();
        auto monitor = monitor_audio_.view();
        if (!session_->process(program, std::as_const(input_).view(), &monitor))
            return false;

        const auto peak = [](std::span<const float> samples) {
            float amplitude = 0.0f;
            for (const float sample : samples)
                amplitude = std::max(amplitude, std::abs(sample));
            return amplitude;
        };
        auto receipt = choc::value::createObject("");
        receipt.setMember("state_generation", static_cast<std::int64_t>(generation));
        receipt.setMember("program_peak", peak(program.channel(0)));
        receipt.setMember("monitor_peak", peak(monitor.channel(0)));
        if (!write_json(directory / ("monitor-" + std::to_string(generation) + ".json"),
                        choc::json::toString(receipt)))
            return false;
        captured_generation_ = generation;
        return true;
    }

  private:
    static constexpr std::uint32_t kFrames = 128;
    playback::PlaybackProgramStore programs_;
    playback::DeferredCompileExecutor executor_;
    playback::PlaybackProgramCompiler compiler_{programs_, executor_, 0us};
    std::optional<playback::PlaybackProgramStore::ReadGuard> program_;
    host::SignalGraph graph_;
    host::TimelineGraphPlaybackBinding binding_{graph_, programs_};
    std::optional<timebase::CompiledMeterMap> meter_;
    std::optional<host::TimelineMonitorSession> session_;
    audio::Buffer<float> input_{1, kFrames};
    audio::Buffer<float> program_audio_{1, kFrames};
    audio::Buffer<float> monitor_audio_{1, kFrames};
    std::optional<std::uint64_t> captured_generation_;
};

int host_main(const std::filesystem::path& exchange) {
    if (!exchange.is_absolute() || kImplementationMarkers[0] != 'P')
        return 64;
    std::filesystem::create_directories(exchange);
    auto preflight = receive_control_host_preflight(inherited_control_host_bootstrap_handle(), 10s,
                                                    std::chrono::system_clock::now());
    if (!preflight)
        return 65;
    MonitorClickProof monitor;
    if (!monitor.prepare())
        return 66;

    auto queue = std::make_shared<MainQueue>();
    const auto thread = std::this_thread::get_id();
    auto rpc = std::make_shared<InspectorMainThreadRpc>(
        InspectorMainThreadRpc::Config{10s, 64},
        [queue](std::function<void()> task) { return queue->post(std::move(task)); },
        [thread] { return thread == std::this_thread::get_id(); });
    auto session_executor = make_control_timeline_monitor_executor(monitor.session(), rpc);
    const auto dispatch = [&](const ControlAdmissionPlan& plan,
                              const ControlRequestEnvelope& request,
                              const ControlExecutionContext& context) {
        if (request.operation_id == "dev.pulp.state/parameter-gesture@1" &&
            std::filesystem::exists(exchange / "omit-gesture-dispatch"))
            return ControlExecutionOutcome{
                .terminal_state = ControlReceiptState::Failed,
                .result = {.result_code = ControlResultCode::NotImplemented}};
        return session_executor(plan, request, context);
    };
    auto host = ControlInstalledHost::start_composed(
        {
            .bootstrap = std::move(*preflight),
            .main_thread_rpc = rpc,
            .trace_inspector = std::make_shared<TraceInspector>(),
            .host_executor = dispatch,
        },
        nullptr);
    if (!host || !host->ready())
        return 67;

    auto binding = choc::value::createObject("");
    binding.setMember("instance_id", host->binding().instance_id);
    binding.setMember("registration_id", host->binding().registration_id);
    binding.setMember("publication_id", host->binding().publication_id);
    if (!write_json(exchange / "binding.json", choc::json::toString(binding)))
        return 68;

    const auto deadline = std::chrono::steady_clock::now() + 120s;
    bool capture_failed = false;
    while (host->ready() && std::chrono::steady_clock::now() < deadline &&
           !std::filesystem::exists(exchange / "stop")) {
        queue->pump();
        if (!monitor.capture(exchange)) {
            capture_failed = true;
            break;
        }
        std::this_thread::sleep_for(1ms);
    }
    const bool success = !capture_failed && std::filesystem::exists(exchange / "stop");
    host->stop();
    rpc->cancel_and_wait();
    binding.setMember("success", success);
    if (!write_json(exchange / "exited.json", choc::json::toString(binding)))
        return 68;
    return success ? 0 : 69;
}
} // namespace

int main(int argc, char** argv) {
    try {
        return argc == 2 ? host_main(argv[1]) : 64;
    } catch (...) {
        return 70;
    }
}

#else

#include "support/control_sample_region_e2e.hpp"

TEST_CASE("monitor click state reaches the live session through CLI, MCP and JavaScript",
          "[inspect][control][monitor-click][e2e]") {
#ifdef __APPLE__
    Root root;
    const auto executable = self();
    REQUIRE_FALSE(executable.empty());
    const auto bin = executable.parent_path();
    const auto cli = bin / "pulp";
    const auto host = bin / "pulp-control-monitor-click-proof-host";
    const auto exchange = root.path / "monitor-click";
    // The sequence only gives consent decisions distinct IDs.
    std::atomic<unsigned> consent_sequence{0};
    ControlBrokerDaemon daemon(
        {.runtime_root = root.runtime,
         .state_root = root.state,
         .sdk_version = "monitor-click-proof",
         .executable_path = executable,
         .process_generation = 4003,
         .installed_host_selections = {{.host_id = "monitor-click-proof",
                                        .intent = {.executable = host,
                                                   .arguments = {exchange.string()},
                                                   .working_directory = host.parent_path(),
                                                   .host_tier = ControlHostTier::Standalone}}},
         .decide_consent = [&consent_sequence](const ControlGrantConsentRequest&) {
             return ControlConsentDecision{
                 true,
                 ControlConsentAuthority::TrustedHostUi,
                 "monitor-click-consent-" +
                     std::to_string(consent_sequence.fetch_add(1, std::memory_order_relaxed)),
                 {}};
         }});
    REQUIRE(daemon.start());
    ControlClientConnection management({.endpoint_path = daemon.endpoint_path(),
                                        .expected_broker_executable = bin / "pulp-control-broker"});
    REQUIRE(management.connect());
    REQUIRE(management.manage("enroll").status_id == "accepted");
    const auto prepared =
        management.manage("host-prepare-installed", R"({"host_id":"monitor-click-proof"})", 10s);
    INFO(prepared.explanation);
    REQUIRE(prepared.status_id == "prepared");
    auto launch = choc::value::createObject("");
    launch.setMember("inventory_id", choc::json::parse(prepared.data_json)["inventory_id"]);
    REQUIRE(management.manage("host-launch", choc::json::toString(launch), 10s).status_id ==
            "launched");
    const auto identity = wait_for_instance(management, "dev.pulp.test.monitor-click");
    require_instance_binding(wait_json(exchange / "binding.json"), identity);
    const std::string instance(identity["instance_id"].getString());
    const auto operations = daemon.state_directory() / "operations";

    constexpr std::string_view kRead = "dev.pulp.state/read@1";
    constexpr std::string_view kGesture = "dev.pulp.state/parameter-gesture@1";
    constexpr std::string_view kController = "dev.pulp.session/control@1";
    constexpr std::string_view kCatalog = R"({"include_catalog":true})";
    constexpr std::int64_t kEnabledId = 0x636c6b65;
    const auto gesture = [=](int value, std::string_view key) {
        auto input = choc::value::createObject("");
        input.setMember("parameter_id", kEnabledId);
        input.setMember("normalized_value", value);
        input.setMember("idempotency_key", std::string(key));
        return choc::json::toString(input, false);
    };
    const auto grant =
        run(cli, root.runtime,
            {"control", "grant-request", "--instance", instance, "--profile", "develop", "--json"});
    REQUIRE(grant.exit_code == 0);
    const std::string grant_id(
        choc::json::parse(grant.stdout_output)["data"]["grant_id"].getString());
    REQUIRE_FALSE(grant_id.empty());
    const auto cli_call = [&](std::string_view operation, std::string_view input) {
        return run(cli, root.runtime,
                   {"control", "call", "--instance", instance, std::string(operation), "--params",
                    std::string(input), "--grant", grant_id, "--json"});
    };
    const auto cli_completed = [&](std::string_view operation, std::string_view input) {
        const auto response = cli_call(operation, input);
        REQUIRE(response.exit_code == 0);
        return choc::json::parse(response.stdout_output);
    };
    const auto require_completed = [&](choc::value::ValueView receipt, std::string_view operation) {
        REQUIRE(receipt["operation_id"].getString() == operation);
        REQUIRE(receipt["state"].getString() == "completed");
        const auto durable =
            wait_terminal_receipt(operations, std::string(receipt["receipt_id"].getString()));
        CHECK(durable["state"].getString() == "completed");
        CHECK(durable["registration_id"].getString() == identity["registration_id"].getString());
    };
    const auto require_gesture = [&](choc::value::ValueView receipt, choc::value::ValueView detail,
                                     std::int64_t generation) {
        require_completed(receipt, kGesture);
        CHECK(detail["receipt_id"].getString() == receipt["receipt_id"].getString());
        CHECK(detail["applied"].getBool());
        CHECK(detail["state_generation"].getInt64() == generation);
    };
    const auto require_click = [&](std::int64_t generation, bool audible) {
        const auto capture =
            wait_json(exchange / ("monitor-" + std::to_string(generation) + ".json"));
        REQUIRE(capture["state_generation"].getInt64() == generation);
        CHECK(capture["program_peak"].get<double>() == 0.0);
        if (audible)
            CHECK(capture["monitor_peak"].get<double>() > 0.0);
        else
            CHECK(capture["monitor_peak"].get<double>() == 0.0);
    };
    const auto enabled = [=](choc::value::ValueView detail) {
        for (const auto parameter : detail["parameters"])
            if (parameter["id"].getInt64() == kEnabledId)
                return parameter["value"].get<double>();
        FAIL("click enable is missing from the live state");
        return -1.0;
    };
    const auto initial_read = cli_completed(kRead, kCatalog);
    require_completed(initial_read, kRead);
    const auto initial = initial_read["detail"];
    const auto initial_generation = initial["state_generation"].getInt64();
    std::set<std::int64_t> ids;
    for (const auto parameter : initial["parameters"])
        ids.insert(parameter["id"].getInt64());
    const std::set<std::int64_t> expected_ids{0x636c6b61, 0x636c6b62, 0x636c6b63, kEnabledId,
                                              0x636c6b6c};
    CHECK(ids == expected_ids);
    CHECK(enabled(initial) == 0.0);
    require_click(initial_generation, false);

    require_completed(cli_completed(kController, R"({"action":"acquire"})"), kController);
    const auto cli_gesture = cli_completed(kGesture, gesture(1, "monitor-click-cli"));
    require_gesture(cli_gesture, cli_gesture["detail"], initial_generation + 1);
    const auto cli_read = cli_completed(kRead, kCatalog);
    require_completed(cli_read, kRead);
    CHECK(enabled(cli_read["detail"]) == 1.0);
    require_click(initial_generation + 1, true);
    require_completed(cli_completed(kController, R"({"action":"release"})"), kController);

    const auto mcp = bin / "pulp-mcp";
    const auto responses = run_mcp(
        mcp, root.runtime,
        mcp_call(1, "pulp_control_state_read", instance, kCatalog) +
            mcp_call(2, "pulp_control_session_control", instance, R"({"action":"acquire"})") +
            mcp_call(3, "pulp_control_state_parameter_gesture", instance,
                     gesture(0, "monitor-click-mcp")) +
            mcp_call(4, "pulp_control_state_read", instance, kCatalog) +
            mcp_call(5, "pulp_control_session_control", instance, R"({"action":"release"})"));
    REQUIRE(responses.size() == 5);
    for (const auto& response : responses)
        REQUIRE_FALSE(response["result"]["isError"].getWithDefault<bool>(false));
    const auto mcp_before = responses[0]["result"]["structuredContent"];
    const auto mcp_gesture = responses[2]["result"]["structuredContent"];
    const auto mcp_after = responses[3]["result"]["structuredContent"];
    require_completed(mcp_before, kRead);
    CHECK(choc::json::toString(mcp_before["result"], false) ==
          choc::json::toString(cli_read["detail"], false));
    require_gesture(mcp_gesture, mcp_gesture["result"], initial_generation + 2);
    require_completed(mcp_after, kRead);
    CHECK(enabled(mcp_after["result"]) == 0.0);
    require_click(initial_generation + 2, false);

    auto final_generation = initial_generation + 2;
#ifdef PULP_MONITOR_CLICK_NODE
    const auto javascript =
        run(PULP_MONITOR_CLICK_NODE, root.runtime,
            {"--input-type=module", "-e", R"JS(
            import { pathToFileURL } from "node:url";
            const [module, executable, instanceId, grantId, parameterId] = process.argv.slice(1);
            const { createControlStateClient } = await import(pathToFileURL(module).href);
            const client = createControlStateClient({ executable, instanceId, grantId });
            const acquire = client.acquireController();
            const write = client.writeParameter({
                parameterId: Number(parameterId), normalizedValue: 1,
                idempotencyKey: "monitor-click-javascript",
            });
            const read = client.readState();
            const release = client.releaseController();
            console.log(JSON.stringify({ acquire, write, read, release }));
        )JS",
             PULP_MONITOR_CLICK_SOURCE "/examples/capability-control/state-client.mjs",
             cli.string(), instance, grant_id, std::to_string(kEnabledId)});
    REQUIRE(javascript.exit_code == 0);
    const auto js = choc::json::parse(javascript.stdout_output);
    require_completed(js["acquire"], kController);
    require_gesture(js["write"], js["write"]["detail"], ++final_generation);
    require_completed(js["read"], kRead);
    require_completed(js["release"], kController);
    CHECK(enabled(js["read"]["detail"]) == 1.0);
    require_click(final_generation, true);
#else
    FAIL("Node.js is required to run JavaScript receipt parity");
#endif

    const auto before_refusal = cli_completed(kRead, kCatalog);
    require_completed(before_refusal, kRead);
    CHECK(before_refusal["detail"]["state_generation"].getInt64() == final_generation);
#ifdef PULP_MONITOR_CLICK_NODE
    // JavaScript serializes integral numbers such as 0.0 as 0.
    const auto parity =
        run(PULP_MONITOR_CLICK_NODE, root.runtime,
            {"--input-type=module", "-e",
             "import assert from 'node:assert/strict';"
             "assert.deepStrictEqual(JSON.parse(process.argv[1]), JSON.parse(process.argv[2]));",
             choc::json::toString(js["read"]["detail"], false),
             choc::json::toString(before_refusal["detail"], false)});
    INFO(parity.stderr_output);
    CHECK(parity.exit_code == 0);
#endif
    REQUIRE(std::ofstream(exchange / "omit-gesture-dispatch").good());
    require_completed(cli_completed(kController, R"({"action":"acquire"})"), kController);
    const auto rejected = cli_call(
        kGesture, gesture(!enabled(before_refusal["detail"]), "monitor-click-no-dispatch"));
    REQUIRE(rejected.exit_code == 1);
    const auto refusal = choc::json::parse(rejected.stdout_output);
    REQUIRE(refusal["operation_id"].getString() == kGesture);
    REQUIRE(refusal["state"].getString() == "failed");
    const auto durable =
        wait_terminal_receipt(operations, std::string(refusal["receipt_id"].getString()));
    CHECK(durable["state"].getString() == "failed");
    CHECK(durable["result_code"].getString() ==
          control_result_code_id(ControlResultCode::NotImplemented));
    CHECK(durable["registration_id"].getString() == identity["registration_id"].getString());
    const auto after_refusal = cli_completed(kRead, kCatalog);
    require_completed(after_refusal, kRead);
    CHECK(choc::json::toString(before_refusal["detail"], false) ==
          choc::json::toString(after_refusal["detail"], false));
    require_completed(cli_completed(kController, R"({"action":"release"})"), kController);

    REQUIRE(std::ofstream(exchange / "stop").good());
    CHECK(wait_json(exchange / "exited.json")["success"].getBool());
    daemon.stop();
#else
    SKIP("live broker enrollment for this fixture requires macOS");
#endif
}

#endif
