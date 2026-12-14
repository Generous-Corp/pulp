// An installed T1 host composed without Motion: ControlInstalledHost::start_composed
// with no factory. It links pulp::inspect-installed-host-runtime alone, so a
// Motion or view reference anywhere in the installed host fails this link.
//
// Before starting for real it asks start_composed to accept a factory with no
// inspector, an inspector with no factory, and a scrubber with no Motion. Each
// must be refused before the host touches its enrollment; a refusal that comes
// later consumes the one enrollment and the real start then fails. Given a
// fourth argument, it instead starts with a valid pairing and a factory that
// throws or builds nothing, and records whether the start was refused.

#include "support/control_manifest_fixtures.hpp"

#include <pulp/inspect/control_host_preflight.hpp>
#include <pulp/inspect/control_installed_host.hpp>
#include <pulp/inspect/trace_inspector.hpp>

#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>

using namespace std::chrono_literals;
using namespace pulp::inspect;

namespace {
const volatile char kStandalone[] = "PULP_STANDALONE_COMPONENT_V1";
const volatile char kShipping[] = "PULP_INSPECT_SHIPPING_MANIFEST_V1";
const volatile char kProfile[] = "PULP_CONTROL_PROFILE_DEVELOPER_LOCAL_V1";
const volatile pulp::test::ControlManifestMarker kManifest =
    pulp::test::kInstalledHostE2eFixtureMarker;
const volatile char kTraceControl[] = "PULP_INSPECT_CAPABILITY_TRACE_CONTROL_V1";
const volatile char kTraceSession[] = "PULP_INSPECT_CAPABILITY_TRACE_SESSION_CONTROL_V1";
const volatile char kUiInput[] = "PULP_INSPECT_CAPABILITY_UI_INPUT_V1";

class MainThreadQueue {
  public:
    bool post(std::function<void()> task) {
        std::lock_guard lock(mutex_);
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

ControlHostBootstrapRecord copy_of(const ControlHostBootstrapRecord& source) {
    ControlHostBootstrapRecord copy;
    copy.endpoint_path = source.endpoint_path;
    copy.expected_broker = source.expected_broker;
    copy.enrollment_id = source.enrollment_id;
    copy.expires_at_unix_ms = source.expires_at_unix_ms;
    return copy;
}
} // namespace

int main(int argc, char** argv) {
    if ((argc != 3 && argc != 4) || kStandalone[0] != 'P' || kShipping[0] != 'P' ||
        kProfile[0] != 'P' || kManifest.bytes[0] != 'P' || kTraceControl[0] != 'P' ||
        kTraceSession[0] != 'P' || kUiInput[0] != 'P')
        return 64;
    ControlHostPreflightDiagnostics diagnostics;
    auto bootstrap = receive_control_host_preflight(inherited_control_host_bootstrap_handle(), 10s,
                                                    std::chrono::system_clock::now(), &diagnostics);
    if (!bootstrap || bootstrap->enrollment_id.empty())
        return 65;

    auto main_queue = std::make_shared<MainThreadQueue>();
    const auto main_thread = std::this_thread::get_id();
    auto rpc = std::make_shared<InspectorMainThreadRpc>(
        InspectorMainThreadRpc::Config{2s, 4},
        [main_queue](std::function<void()> task) { return main_queue->post(std::move(task)); },
        [main_thread] { return std::this_thread::get_id() == main_thread; });
    const auto config = [&](ControlHostBootstrapRecord record) {
        return ControlInstalledHostConfig{
            .bootstrap = std::move(record),
            .main_thread_rpc = rpc,
            .trace_inspector = std::make_shared<TraceInspector>(),
            // Answers with a code the host itself never uses, so a trace
            // control request that fell through to it would be visible.
            .host_executor =
                [](const ControlAdmissionPlan&, const ControlRequestEnvelope&,
                   const ControlExecutionContext&) {
                    return ControlExecutionOutcome{
                        .terminal_state = ControlReceiptState::Failed,
                        .result = {.result_code = ControlResultCode::StateConflict,
                                   .explanation = "reached the host executor"}};
                },
            // No case here exercises heartbeat expiry. A short TTL let a host starved
            // of CPU on a loaded runner miss it and lose its registration mid-test.
            .heartbeat_interval = 100ms,
            .heartbeat_ttl = 10s,
            .handshake_timeout = 3s,
        };
    };

    // Never dereferenced: the pairing is refused before Motion is built.
    alignas(std::max_align_t) static unsigned char placeholder[1];
    const auto no_motion = [](ControlMotionExecutorConfig) { return ControlOperationExecutor{}; };
    auto factory_without_inspector = config(copy_of(*bootstrap));
    if (ControlInstalledHost::start_composed(std::move(factory_without_inspector), no_motion))
        return 71;
    auto inspector_without_factory = config(copy_of(*bootstrap));
    inspector_without_factory.motion_inspector = reinterpret_cast<MotionInspector*>(placeholder);
    if (ControlInstalledHost::start_composed(std::move(inspector_without_factory), {}))
        return 72;
    auto scrubber_without_motion = config(copy_of(*bootstrap));
    scrubber_without_motion.motion_scrubber = reinterpret_cast<MotionScrubber*>(placeholder);
    if (ControlInstalledHost::start_composed(std::move(scrubber_without_motion), {}))
        return 73;

    // With a valid pairing, a factory that throws or builds nothing must fail
    // the start. Each mode consumes the enrollment, so it is its own launch,
    // and it reports "refused" in place of a registration.
    if (argc == 4) {
        const std::string_view mode = argv[3];
        ControlInstalledHostMotionFactory factory;
        if (mode == "throwing-factory")
            factory = [](ControlMotionExecutorConfig) -> ControlOperationExecutor {
                throw std::runtime_error("Motion factory failed");
            };
        else if (mode == "empty-factory")
            factory = no_motion;
        else
            return 64;
        auto paired = config(std::move(*bootstrap));
        paired.motion_inspector = reinterpret_cast<MotionInspector*>(placeholder);
        const auto started = ControlInstalledHost::start_composed(std::move(paired), factory);
        std::ofstream(argv[1]) << (started ? "started" : "refused") << '\n';
        return started ? 74 : 0;
    }

    auto installed = ControlInstalledHost::start_composed(config(std::move(*bootstrap)), {});
    if (!installed || !installed->ready())
        return 67;
    std::ofstream(argv[1]) << installed->binding().registration_id << '\n';
    bool stopped = false;
    for (unsigned attempt = 0; attempt < 60'000; ++attempt) {
        main_queue->pump();
        if (std::filesystem::exists(argv[2])) {
            stopped = true;
            break;
        }
        std::this_thread::sleep_for(1ms);
    }
    installed->stop();
    main_queue->pump();
    return stopped ? 0 : 68;
}
