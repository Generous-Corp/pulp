#include <catch2/catch_test_macros.hpp>

#include "mcp_control_tool_catalog.hpp"
#include "mcp_control_tools.hpp"
#include "mcp_server.hpp"
#include "mcp_tools_internal.hpp"
#include "support/thread_progress.hpp"

#include <pulp/inspect/capabilities.hpp>
#include <pulp/inspect/control_inspector_client.hpp>
#include <pulp/inspect/control_manifest.hpp>
#include <pulp/inspect/control_protocol.hpp>

#include <choc/text/choc_JSON.h>

#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#if PULP_MCP_ENABLE_INSPECTOR_CLIENT
namespace {

using namespace pulp::inspect;
using namespace pulp_mcp;

struct FakeState {
    std::optional<ControlRequestEnvelope> request;
    std::optional<ControlNegotiationOffer> offer;
    ControlMcpSession::ProgressSink progress;
    bool revoke_during_call = false;
    bool artifact_allowed = true;
    bool artifact_wrong_instance = false;
    bool artifact_chunked = false;
    bool inventory_session_error_once = false;
    bool inventory_empty_until_launch = false;
    bool installed_host_launched = false;
    int installed_host_prepares = 0;
    int installed_host_launches = 0;
    int grant_requests = 0;
    std::vector<std::string> grant_authorities;
    int session_opens = 0;
    std::chrono::milliseconds timeout_step_advance{};
    std::chrono::steady_clock::time_point timeout_clock{};
    std::vector<std::pair<std::string, std::chrono::milliseconds>> timeout_steps;
    std::mutex request_mutex;
    std::condition_variable request_condition;
    bool block_request = false;
    bool request_started = false;
    bool cancellation_seen = false;
    bool vendor_operations = false;
    bool not_built = false;
    bool trace_unavailable = false;
    std::string grant_status;
    // The instance record's `capabilities` array; empty omits it.
    std::string declared_capabilities;
    std::string transport_error;
    bool no_trace_session = false;
};

constexpr std::string_view kFakeVendorOperations =
    R"([{"capability":"dev.pulp.vendor/read@1","description":"Count presets","id":"dev.com.acme/presets.count@1","input_schema":{"additionalProperties":false,"properties":{"bank":{"maxLength":32,"type":"string"}},"type":"object"},"output_schema":{"additionalProperties":false,"properties":{"count":{"type":"integer"}},"required":["count"],"type":"object"},"tier":"read","version":1},{"capability":"dev.pulp.vendor/render@1","description":"Render a phrase","id":"dev.com.acme/notes.play@1","input_schema":{"additionalProperties":false,"properties":{},"type":"object"},"output_schema":{"additionalProperties":false,"properties":{"count":{"type":"integer"}},"required":["count"],"type":"object"},"tier":"render","version":1}])";

class FakeTransport final : public ControlClientTransport {
  public:
    explicit FakeTransport(std::shared_ptr<FakeState> state) : state_(std::move(state)) {}

    ControlTransportDispatchResult dispatch(std::string_view encoded,
                                            std::chrono::milliseconds timeout) override {
        auto envelope = decode_control_envelope(encoded);
        if (!envelope)
            return {.error_code = "decode", .explanation = "invalid request"};
        if (const auto* offer = std::get_if<ControlNegotiationOffer>(&envelope->payload)) {
            record_timeout("negotiate", timeout);
            state_->offer = *offer;
            return encoded_response(ControlEnvelope{
                .payload = ControlNegotiationResult{
                    .status = ControlNegotiationStatus::Accepted,
                    .selected_version = kControlProtocolVersion,
                    .features = {"artifacts", "cancellation", "progress", "receipts"}}});
        }
        if (const auto* request = std::get_if<ControlRequestEnvelope>(&envelope->payload)) {
            record_timeout("request", timeout);
            state_->request = *request;
            if (!state_->transport_error.empty())
                return {.error_code = state_->transport_error,
                        .explanation = "opaque broker denial"};
            if (state_->block_request) {
                std::unique_lock lock(state_->request_mutex);
                state_->request_started = true;
                state_->request_condition.notify_all();
                if (!state_->request_condition.wait_for(lock, pulp::test::kProgressDeadline, [&] {
                        return state_->cancellation_seen;
                    })) {
                    return {.error_code = "cancellation-timeout",
                            .explanation = "test transport did not observe cancellation"};
                }
            }
            if (state_->progress)
                state_->progress({.request_id = request->request_id,
                                  .receipt_id = "receipt-1",
                                  .sequence = 1,
                                  .current = 1,
                                  .total = 2,
                                  .detail_json = R"({"phase":"read"})"});
            if (state_->not_built)
                return encoded_response(ControlEnvelope{
                    .payload = ControlReceiptEnvelope{
                        .request_id = request->request_id,
                        .receipt_id = "receipt-1",
                        .operation_id = request->operation_id,
                        .operation_version = request->operation_version,
                        .state = ControlReceiptState::Failed,
                        .result_code = ControlResultCode::NotBuilt,
                        .explanation = "selected target has no executor",
                        .detail_json = state_->trace_unavailable
                                           ? *encode_control_legacy_inspector_error(
                                                 {.error_code = "tracing_unavailable",
                                                  .error_message = "tracing is compiled out",
                                                  .error_data_json = R"({"compiled_in":false})"})
                                           : "{}"}});
            const auto revoked = state_->revoke_during_call;
            const auto detail = request->operation_id == "dev.pulp.trace/session-control@1"
                                    ? R"({"active":true,"compiled_in":true,"ok":true})"
                                : request->operation_id.starts_with("dev.com.acme/")
                                    ? R"({"count":3})"
                                    : R"({"generation":1,"parameters":[]})";
            return encoded_response(ControlEnvelope{
                .payload = ControlReceiptEnvelope{
                    .request_id = request->request_id,
                    .receipt_id = "receipt-1",
                    .operation_id = request->operation_id,
                    .operation_version = request->operation_version,
                    .state = revoked ? ControlReceiptState::CompletedAfterRevocation
                                     : ControlReceiptState::Completed,
                    .result_code = revoked
                                       ? std::optional{ControlResultCode::CompletedAfterRevocation}
                                       : std::nullopt,
                    .explanation = revoked ? "grant revoked while applying" : "",
                    .detail_json = detail}});
        }
        if (const auto* cancel = std::get_if<ControlCancelEnvelope>(&envelope->payload)) {
            {
                std::lock_guard lock(state_->request_mutex);
                state_->cancellation_seen = true;
            }
            state_->request_condition.notify_all();
            return encoded_response(ControlEnvelope{
                .payload = ControlReceiptEnvelope{.request_id = cancel->request_id,
                                                  .receipt_id = "receipt-cancel",
                                                  .operation_id = "dev.pulp.state/read@1",
                                                  .state = ControlReceiptState::Running,
                                                  .explanation = "cancellation requested",
                                                  .detail_json = "{}"}});
        }
        return {.error_code = "unexpected", .explanation = "unexpected envelope"};
    }

    ControlArtifactReadResult read_artifact(std::string_view artifact_id, std::uint64_t offset,
                                            std::size_t, std::chrono::milliseconds) override {
        if (!state_->artifact_allowed)
            return {.status = ControlArtifactStatus::Unauthorized,
                    .explanation = "artifact ACL denied this client"};
        ControlArtifactMetadata metadata;
        metadata.artifact_id = std::string(artifact_id);
        metadata.lineage.producer_registration_id = "registration-1";
        metadata.lineage.instance_id =
            state_->artifact_wrong_instance ? "instance-2" : "instance-1";
        metadata.lineage.publication_id = "publication-1";
        metadata.sha256 = std::string(64, 'a');
        metadata.byte_size = state_->artifact_chunked ? 6 : 3;
        metadata.content_type = "application/octet-stream";
        const auto second_chunk = state_->artifact_chunked && offset == 3;
        return {.status = ControlArtifactStatus::Read,
                .metadata = std::move(metadata),
                .bytes = second_chunk ? std::vector<std::uint8_t>{'d', 'e', 'f'}
                                      : std::vector<std::uint8_t>{'a', 'b', 'c'},
                .eof = !state_->artifact_chunked || second_chunk};
    }

  private:
    void record_timeout(std::string label, std::chrono::milliseconds timeout) {
        if (state_->timeout_step_advance <= std::chrono::milliseconds::zero())
            return;
        state_->timeout_steps.emplace_back(std::move(label), timeout);
        state_->timeout_clock += state_->timeout_step_advance;
    }

    static ControlTransportDispatchResult encoded_response(ControlEnvelope envelope) {
        return {.encoded_response = encode_control_envelope(envelope)};
    }
    std::shared_ptr<FakeState> state_;
};

class FakeSession final : public ControlMcpSession {
  public:
    explicit FakeSession(std::shared_ptr<FakeState> state)
        : state_(std::move(state)), transport_(state_) {}

    ControlClientTransport& transport() override {
        return transport_;
    }
    ControlManagementResult manage(std::string_view command, std::string_view params_json,
                                   std::chrono::milliseconds timeout) override {
        if (state_->timeout_step_advance > std::chrono::milliseconds::zero()) {
            state_->timeout_steps.emplace_back(std::string(command), timeout);
            state_->timeout_clock += state_->timeout_step_advance;
        }
        if (command == "instances") {
            if (state_->inventory_session_error_once) {
                state_->inventory_session_error_once = false;
                return {.status_id = "session-superseded", .explanation = "test session expired"};
            }
            if (state_->inventory_empty_until_launch && !state_->installed_host_launched)
                return {.status_id = "completed",
                        .data_json = R"({"schema":"pulp.control.instances.v1","instances":[]})"};
            if (state_->vendor_operations)
                return {
                    .status_id = "completed",
                    .data_json =
                        std::string(
                            R"({"schema":"pulp.control.instances.v1","instances":[{"instance_id":"instance-1","plugin_id":"com.acme.synth","profile":"developer-local","publication_id":"publication-1","registration_id":"registration-1","session_id":"session-1","vendor_operations":)") +
                        std::string(kFakeVendorOperations) + "}]}"};
            return {
                .status_id = "completed",
                .data_json =
                    std::string(
                        R"({"schema":"pulp.control.instances.v1","instances":[{"instance_id":"instance-1","plugin_id":"dev.pulp.fixture","profile":"developer-local","publication_id":"publication-1","registration_id":"registration-1","session_id":"session-1")") +
                    (state_->declared_capabilities.empty()
                         ? std::string{}
                         : ",\"capabilities\":" + state_->declared_capabilities) +
                    "}]}"};
        }
        if (command == "host-prepare-installed") {
            const auto params = choc::json::parse(params_json);
            REQUIRE(params["host_id"].getString() == "ordinary-standalone");
            ++state_->installed_host_prepares;
            return {
                .status_id = "prepared",
                .data_json =
                    R"({"schema":"pulp.control.host-prepare-installed.v1","host_id":"ordinary-standalone","inventory_id":"inventory-1"})"};
        }
        if (command == "host-launch") {
            const auto params = choc::json::parse(params_json);
            REQUIRE(params["inventory_id"].getString() == "inventory-1");
            ++state_->installed_host_launches;
            state_->installed_host_launched = true;
            return {.status_id = "launched",
                    .data_json =
                        R"({"schema":"pulp.control.host-launch.v1","inventory_id":"inventory-1"})"};
        }
        if (command == "grant-request") {
            ++state_->grant_requests;
            if (!state_->grant_status.empty())
                return {.status_id = state_->grant_status,
                        .explanation = "selected target grant was refused"};
            const auto params = choc::json::parse(params_json);
            REQUIRE(params["instance_id"].getString() == "instance-1");
            if (params.hasObjectMember("operation_id"))
                state_->grant_authorities.push_back(
                    "operation:" + std::string(params["operation_id"].getString()));
            else if (params.hasObjectMember("profile"))
                state_->grant_authorities.push_back("profile:" +
                                                    std::string(params["profile"].getString()));
            if (params.hasObjectMember("operation_id") &&
                params["operation_id"].getString() == "dev.pulp.runtime/evaluate@1")
                return {.status_id = "consent-required",
                        .explanation = "broker-owned consent is required"};
            return {
                .status_id = "granted",
                .data_json =
                    R"({"schema":"pulp.control.grant.v1","grant_id":"grant-1","instance_id":"instance-1"})"};
        }
        if (command == "revoke")
            return {.status_id = "revoked",
                    .data_json = R"({"schema":"pulp.control.revoke.v1","grant_id":"grant-1"})"};
        return {.status_id = "invalid-request", .explanation = "unsupported"};
    }
    std::string_view client_id() const override {
        return "client-1";
    }
    void set_progress_sink(ProgressSink sink) override {
        state_->progress = std::move(sink);
    }

  private:
    std::shared_ptr<FakeState> state_;
    FakeTransport transport_;
};

class FakeTraceOpener final : public InspectorControlSessionOpener {
  public:
    explicit FakeTraceOpener(std::shared_ptr<FakeState> state) : state_(std::move(state)) {}

    std::optional<InspectorControlSession> open(std::chrono::milliseconds) override {
        if (state_->no_trace_session)
            return std::nullopt;
        return InspectorControlSession{
            .transport = std::make_unique<FakeTransport>(state_),
            .client_id = ControlClientId{"client-1"},
            .registration_id = ControlRegistrationId{"registration-1"},
            .grant_id = ControlGrantId{"grant-1"},
            .instance_generation = "publication-1",
            .target = {"session-1", "instance-1", "publication-1"},
        };
    }

  private:
    std::shared_ptr<FakeState> state_;
};

ControlMcpSessionFactory factory(std::shared_ptr<FakeState> state) {
    return [state = std::move(state)](std::chrono::milliseconds timeout) {
        ++state->session_opens;
        if (state->timeout_step_advance > std::chrono::milliseconds::zero()) {
            state->timeout_steps.emplace_back("session", timeout);
            state->timeout_clock += state->timeout_step_advance;
        }
        return ControlMcpOpenResult{.session = std::make_unique<FakeSession>(state)};
    };
}

std::string state_read_args(std::string_view grant = {}) {
    return std::string(R"({"instance_id":"instance-1",)") +
           (grant.empty() ? "" : R"("grant_id":")" + std::string(grant) + "\",") +
           R"("input":{"include_catalog":false,"include_sensitive":false}})";
}

} // namespace

TEST_CASE("Vellum-mode MCP dispatches through the broker before replacement guidance",
          "[mcp][control][vellum]") {
    auto state = std::make_shared<FakeState>();
    set_control_mcp_session_factory_for_test(factory(state));
    struct Reset {
        ~Reset() {
            configure_ui_from_vellum_for_testing(std::nullopt);
            reset_control_mcp_session_factory_for_test();
        }
    } reset;
    configure_ui_from_vellum_for_testing(true);

    const auto request = [] {
        return pulp_mcp::server::handle_request(
            R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"pulp_control_trace_session_control","arguments":{"instance_id":"instance-1","input":{"action":"start"}}}})");
    };

    const auto supported_response = choc::json::parse(request());
    const auto supported = supported_response["result"];
    REQUIRE(!supported.hasObjectMember("isError"));
    REQUIRE(state->request.has_value());
    CHECK(state->request->operation_id == "dev.pulp.trace/session-control@1");
    CHECK(state->request->grant_id == "grant-1");
    CHECK(state->grant_requests == 1);

    state->request.reset();
    state->not_built = true;
    const auto unavailable_response = choc::json::parse(request());
    const auto unavailable = unavailable_response["result"];
    REQUIRE(state->request.has_value());
    const auto error = unavailable["structuredContent"]["error"];
    REQUIRE(error["code"].getString() == "capability-unavailable");
    CHECK(error["tracking"].getString() == "https://github.com/Generous-Corp/pulp/issues/13180");
    CHECK(error["data"]["request_id"].getString() == state->request->request_id);
    CHECK(error["data"]["receipt_id"].getString() == "receipt-1");
    CHECK(error["data"]["operation_id"].getString() == "dev.pulp.trace/session-control@1");
    CHECK(error["data"]["progress"].size() == 1);
    CHECK(std::string(error["message"].getString()).find("selected target has no executor") !=
          std::string::npos);

    configure_ui_from_vellum_for_testing(false);
    const auto native_response = choc::json::parse(request());
    const auto native = native_response["result"];
    CHECK(native["structuredContent"]["error"]["code"].getString() == "not_built");
    configure_ui_from_vellum_for_testing(true);
    state->not_built = false;
    for (const auto code : {"admission-denied", "permission-denied"}) {
        state->transport_error = code;
        const auto denied = choc::json::parse(request());
        const auto denied_error = denied["result"]["structuredContent"]["error"];
        CHECK(denied_error["code"].getString() == code);
        CHECK_FALSE(denied_error.hasObjectMember("replacement"));
        CHECK(denied_error["data"]["may_have_applied"].getBool());
    }
}

TEST_CASE("Vellum-mode MCP names the issue and the way back for each operation it lacks",
          "[mcp][control][vellum]") {
    auto state = std::make_shared<FakeState>();
    set_control_mcp_session_factory_for_test(factory(state));
    struct Reset {
        ~Reset() {
            configure_ui_from_vellum_for_testing(std::nullopt);
            reset_control_mcp_session_factory_for_test();
        }
    } reset;
    configure_ui_from_vellum_for_testing(true);

    constexpr const char* kPulpIssue = "https://github.com/Generous-Corp/pulp/issues/13175";
    constexpr const char* kRebuild = "-DPULP_UI_FROM_VELLUM_IN_TREE=OFF";
    struct Gap {
        const char* tool;
        const char* input;
        const char* tracking;
        const char* way_back;
    };
    const Gap gaps[] = {
        {"pulp_control_ui_capture", R"({"target":"window","format":"png"})", kPulpIssue, kRebuild},
        {"pulp_control_ui_input",
         R"({"kind":"pointer","target_id":"gain","view_generation":"1","event":{"phase":"down","x":1,"y":1}})",
         kPulpIssue, kRebuild},
        {"pulp_control_ui_observe", "{}", kPulpIssue, kRebuild},
        {"pulp_control_logs_read", "{}", kPulpIssue, kRebuild},
        {"pulp_control_trace_control", R"({"action":"motion-pause"})", kPulpIssue, kRebuild},
        {"pulp_control_runtime_evaluate",
         R"({"source":"1","timeout_ms":100,"idempotency_key":"key-1"})", kPulpIssue, kRebuild},
        // No plug-in can declare it, so rebuilding one is no way back.
        {"pulp_control_gpu_health_read", "{}", "https://github.com/Generous-Corp/vellum/issues/891",
         "never a plug-in"},
    };
    const auto call = [](const Gap& gap, const char* authority) {
        return choc::json::parse(pulp_mcp::server::handle_request(
            std::string(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":")") +
            gap.tool + R"(","arguments":{"instance_id":"instance-1",)" + authority + R"("input":)" +
            gap.input + "}}}"));
    };
    const auto check_guidance = [](const choc::value::ValueView& response, const Gap& gap) {
        const auto error = response["result"]["structuredContent"]["error"];
        CHECK(error["code"].getString() == "capability-unavailable");
        CHECK(std::string(error["message"].getString()).find("may come from Vellum mode") !=
              std::string::npos);
        CHECK(error["tracking"].getString() == gap.tracking);
        CHECK(std::string(error["replacement"].getString()).find(gap.way_back) !=
              std::string::npos);
    };
    for (const auto& gap : gaps) {
        INFO(gap.tool);
        // The target has part of what the caller asks for, but not this
        // operation. Refused before a grant, with a profile, an existing grant
        // or neither: the broker would grant the rest and then report a
        // permission failure.
        state->not_built = false;
        state->declared_capabilities =
            R"(["dev.pulp.instance/read@1","dev.pulp.state/read@1","dev.pulp.session/control@1"])";
        for (const char* authority : {"", R"("profile":"develop",)", R"("grant_id":"grant-1",)"}) {
            INFO(authority);
            state->request.reset();
            state->grant_requests = 0;
            check_guidance(call(gap, authority), gap);
            CHECK(state->grant_requests == 0);
            CHECK_FALSE(state->request.has_value());
        }
        // The target declares it but its executor does not have it.
        state->declared_capabilities.clear();
        state->not_built = true;
        check_guidance(call(gap, R"("grant_id":"grant-1",)"), gap);
        CHECK(state->request.has_value());
    }

    // One the target does declare still goes to the broker.
    state->not_built = false;
    state->declared_capabilities = R"(["dev.pulp.state/read@1"])";
    state->request.reset();
    const auto read = choc::json::parse(pulp_mcp::server::handle_request(
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"pulp_control_state_read","arguments":)" +
        state_read_args() + "}}"));
    CHECK_FALSE(read["result"].hasObjectMember("isError"));
    CHECK(state->request.has_value());
}

TEST_CASE("Vellum-mode trace aliases dispatch to an authorized target", "[mcp][control][vellum]") {
    auto state = std::make_shared<FakeState>();
    pulp_mcp::server::set_trace_control_session_opener_for_test(
        std::make_shared<FakeTraceOpener>(state));
    struct Reset {
        ~Reset() {
            configure_ui_from_vellum_for_testing(std::nullopt);
            pulp_mcp::server::set_trace_control_session_opener_for_test({});
        }
    } reset;
    configure_ui_from_vellum_for_testing(true);
    const auto request = [] {
        return pulp_mcp::server::handle_request(
            R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"pulp_trace_start","arguments":{}}})");
    };
    const auto supported = choc::json::parse(request());
    REQUIRE(!supported["result"].hasObjectMember("isError"));
    REQUIRE(state->request.has_value());
    CHECK(state->request->grant_id == "grant-1");

    state->request.reset();
    state->not_built = true;
    const auto unavailable = choc::json::parse(request());
    REQUIRE(state->request.has_value());
    CHECK(unavailable["result"]["structuredContent"]["error"]["code"].getString() ==
          "capability-unavailable");
    state->request.reset();
    state->trace_unavailable = true;
    const auto compiled_out = choc::json::parse(request());
    REQUIRE(state->request.has_value());
    const auto error = compiled_out["result"]["structuredContent"]["error"];
    CHECK(error["code"].getString() == "capability-unavailable");
    CHECK_FALSE(error["data"]["compiled_in"].getBool());
    CHECK(std::string(error["replacement"].getString()).find("-DPULP_TRACING=ON") !=
          std::string::npos);
    CHECK(error["message"].getString() == "tracing is compiled out");
    state->no_trace_session = true;
    const auto no_session = choc::json::parse(request());
    const auto no_session_error = no_session["result"]["structuredContent"]["error"];
    CHECK(no_session_error["code"].getString() == "control_session_unavailable");
    CHECK_FALSE(no_session_error.hasObjectMember("replacement"));
}

TEST_CASE("Vellum guidance distinguishes absent capability from denied consent",
          "[mcp][control][vellum]") {
    auto state = std::make_shared<FakeState>();
    set_control_mcp_session_factory_for_test(factory(state));
    struct Reset {
        ~Reset() {
            configure_ui_from_vellum_for_testing(std::nullopt);
            reset_control_mcp_session_factory_for_test();
        }
    } reset;
    configure_ui_from_vellum_for_testing(true);
    const auto request = [] {
        return pulp_mcp::server::handle_request(
            R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"pulp_control_gpu_health_read","arguments":{"instance_id":"instance-1","input":{}}}})");
    };
    state->grant_status = "capability-unavailable";
    const auto absent = choc::json::parse(request());
    const auto absent_error = absent["result"]["structuredContent"]["error"];
    CHECK(absent_error["code"].getString() == "capability-unavailable");
    CHECK(absent_error["data"]["status"].getString() == "capability-unavailable");
    CHECK(absent_error["tracking"].getString() ==
          "https://github.com/Generous-Corp/vellum/issues/891");
    CHECK(std::string(absent_error["replacement"].getString())
              .find("gpu-compute.magnitude.v1 --artifacts") != std::string::npos);
    CHECK_FALSE(state->request.has_value());
    REQUIRE(state->grant_requests == 1);

    state->grant_status = "consent-required";
    const auto denied = choc::json::parse(request());
    const auto denied_error = denied["result"]["structuredContent"]["error"];
    CHECK(denied_error["code"].getString() == "consent-required");
    CHECK_FALSE(denied_error.hasObjectMember("replacement"));
    CHECK_FALSE(state->request.has_value());
    CHECK(state->grant_requests == 2);
}

TEST_CASE("control MCP bindings are generated from every canonical operation",
          "[mcp][control][protocol]") {
    auto state = std::make_shared<FakeState>();
    ControlMcpAdapter adapter(factory(state));
    const auto tools = adapter.tools_json_fragment();
    for (const auto& operation : control_operation_registry()) {
        INFO(operation.id);
        auto suffix = std::string(operation.id.substr(std::string_view("dev.pulp.").size()));
        suffix.resize(suffix.size() - 2);
        for (auto& character : suffix)
            if (!std::isalnum(static_cast<unsigned char>(character)))
                character = '_';
        if (capability_is_grantable(operation.capability) ||
            operation.capability == InspectorCapability::ArtifactRead) {
            REQUIRE(tools.find("\"name\":\"pulp_control_" + suffix + "\"") != std::string::npos);
            REQUIRE(tools.find(std::string(operation.input_schema_json)) != std::string::npos);
            REQUIRE(tools.find(std::string(operation.output_schema_json)) != std::string::npos);
        } else {
            REQUIRE(tools.find("\"name\":\"pulp_control_" + suffix + "\"") == std::string::npos);
        }
    }
    REQUIRE(tools.find("\"required\":[\"instance_id\",\"input\"]") != std::string::npos);
    REQUIRE(tools.find("\"name\":\"pulp_control_grant_request\"") != std::string::npos);
}

TEST_CASE("sequencer transport loop operations reach the generic MCP catalog",
          "[mcp][control][protocol][sequencer]") {
    auto state = std::make_shared<FakeState>();
    ControlMcpAdapter adapter(factory(state));
    const auto tools = adapter.tools_json_fragment();

    const auto read = tools.find("\"name\":\"pulp_control_sequencer_transport_loop_read\"");
    const auto write = tools.find("\"name\":\"pulp_control_sequencer_transport_loop_write\"");
    REQUIRE(read != std::string::npos);
    REQUIRE(write != std::string::npos);
    REQUIRE(adapter.owns_tool("pulp_control_sequencer_transport_loop_read"));
    REQUIRE(adapter.owns_tool("pulp_control_sequencer_transport_loop_write"));

    REQUIRE(tools.find("dev.pulp.sequencer/transport.loop.read@1", read) != std::string::npos);
    REQUIRE(tools.find("\"readOnlyHint\":true", read) != std::string::npos);
    REQUIRE(tools.find("\"idempotentHint\":true", read) != std::string::npos);
    REQUIRE(tools.find("dev.pulp.sequencer/transport.loop.write@1", write) != std::string::npos);
    REQUIRE(tools.find("\"readOnlyHint\":false", write) != std::string::npos);
    REQUIRE(tools.find("\"idempotentHint\":false", write) != std::string::npos);
    REQUIRE(tools.find("\"destructiveHint\":false", write) != std::string::npos);

    const auto* read_operation =
        pulp_mcp::detail::control_operation_for_tool("pulp_control_sequencer_transport_loop_read");
    const auto* write_operation =
        pulp_mcp::detail::control_operation_for_tool("pulp_control_sequencer_transport_loop_write");
    REQUIRE(read_operation != nullptr);
    REQUIRE(write_operation != nullptr);
    CHECK(read_operation->capability == InspectorCapability::SequencerTransportRead);
    CHECK(write_operation->capability == InspectorCapability::SequencerTransportWrite);
    CHECK(capability_is_grantable(InspectorCapability::SequencerTransportRead));
    CHECK(capability_is_grantable(InspectorCapability::SequencerTransportWrite));
}

TEST_CASE("control MCP calls only vendor operations the exact instance declares",
          "[mcp][control][vendor]") {
    auto state = std::make_shared<FakeState>();
    state->vendor_operations = true;
    ControlMcpAdapter adapter(factory(state));
    REQUIRE(adapter.owns_tool("pulp_control_vendor_call"));
    REQUIRE(adapter.tools_json_fragment().find("\"name\":\"pulp_control_vendor_call\"") !=
            std::string::npos);

    // Discovery passes plugin-authored descriptions through as data, exactly
    // as the broker reported them; the adapter neither rewrites nor executes them.
    const auto instances = adapter.call_tool("pulp_control_instances", "{}");
    REQUIRE(instances.find("\"isError\":true") == std::string::npos);
    const auto parsed = choc::json::parse(instances);
    const auto listed = parsed["structuredContent"]["instances"][0]["vendor_operations"];
    REQUIRE(listed.size() == 2);
    CHECK(listed[0]["description"].getString() == "Count presets");
    CHECK(listed[1]["description"].getString() == "Render a phrase");

    // A Pulp-reserved or malformed id never reaches the broker.
    for (const auto* id : {"dev.pulp.state/read@1", "dev.com.acme/presets.count", "com.acme/x@1"}) {
        INFO(id);
        const auto rejected =
            adapter.call_tool("pulp_control_vendor_call",
                              std::string(R"({"instance_id":"instance-1","operation_id":")") + id +
                                  R"(","input":{}})");
        REQUIRE(rejected.find("invalid-arguments") != std::string::npos);
    }
    REQUIRE_FALSE(state->request.has_value());

    const auto undeclared = adapter.call_tool(
        "pulp_control_vendor_call",
        R"({"instance_id":"instance-1","operation_id":"dev.com.acme/presets.delete@1","input":{}})");
    REQUIRE(undeclared.find("unknown-operation") != std::string::npos);

    const auto invalid_input = adapter.call_tool(
        "pulp_control_vendor_call",
        R"({"instance_id":"instance-1","operation_id":"dev.com.acme/presets.count@1","input":{"bank":7}})");
    REQUIRE(invalid_input.find("invalid-arguments") != std::string::npos);
    REQUIRE_FALSE(state->request.has_value());

    const auto completed = adapter.call_tool(
        "pulp_control_vendor_call",
        R"({"instance_id":"instance-1","operation_id":"dev.com.acme/presets.count@1","input":{"bank":"factory"}})");
    INFO(completed);
    REQUIRE(completed.find("\"isError\":true") == std::string::npos);
    auto compact = completed;
    std::erase(compact, ' ');
    REQUIRE(compact.find(R"("result":{"count":3})") != std::string::npos);
    REQUIRE(state->request.has_value());
    REQUIRE(state->request->operation_id == "dev.com.acme/presets.count@1");
    REQUIRE(state->request->operation_version == 1);
    REQUIRE(state->request->params_json.find("factory") != std::string::npos);
    // A read-tier operation rides the read-only profile grant.
    REQUIRE(state->grant_authorities == std::vector<std::string>{"profile:inspect-readonly"});

    // A render-tier operation is outside every profile, so the adapter asks
    // for a single-operation grant the broker decides on.
    state->grant_authorities.clear();
    (void)adapter.call_tool(
        "pulp_control_vendor_call",
        R"({"instance_id":"instance-1","operation_id":"dev.com.acme/notes.play@1","input":{}})");
    REQUIRE(state->grant_authorities ==
            std::vector<std::string>{"operation:dev.com.acme/notes.play@1"});
}

TEST_CASE("control MCP inventory bootstraps the broker-owned installed host",
          "[mcp][control][inventory][installed-host]") {
    auto state = std::make_shared<FakeState>();
    state->inventory_empty_until_launch = true;
    ControlMcpAdapter adapter(factory(state));

    const auto first = adapter.call_tool("pulp_control_instances", "{}");
    REQUIRE(first.find("\"isError\":true") == std::string::npos);
    const auto first_json = choc::json::parse(first);
    REQUIRE(first_json["structuredContent"]["instances"].size() == 1);
    CHECK(first_json["structuredContent"]["instances"][0]["instance_id"].getString() ==
          "instance-1");
    CHECK(state->installed_host_prepares == 1);
    CHECK(state->installed_host_launches == 1);

    const auto repeated = adapter.call_tool("pulp_control_instances", "{}");
    REQUIRE(repeated.find("\"isError\":true") == std::string::npos);
    CHECK(state->installed_host_prepares == 1);
    CHECK(state->installed_host_launches == 1);
}

TEST_CASE("control MCP grant requests accept exactly one authority selector",
          "[mcp][control][grant][operation]") {
    auto state = std::make_shared<FakeState>();
    ControlMcpAdapter adapter(factory(state));

    for (const auto* arguments : {
             R"({"profile":"develop"})",
             R"({"instance_id":"","profile":"develop"})",
             R"({"instance_id":1,"profile":"develop"})",
             R"({"instance_id":"instance-1"})",
             R"({"instance_id":"instance-1","profile":"develop","operation_id":"operation-1"})",
             R"({"instance_id":"instance-1","profile":"develop","operation_id":null})",
             R"({"instance_id":"instance-1","profile":"","operation_id":"operation-1"})",
             R"({"instance_id":"instance-1","profile":[]})",
             R"({"instance_id":"instance-1","profile":"custom"})",
             R"({"instance_id":"instance-1","operation_id":""})",
             R"({"instance_id":"instance-1","operation_id":false})",
             R"({"instance_id":"instance-1","profile":"develop","scope":"extra"})",
         }) {
        CAPTURE(arguments);
        const auto refused = adapter.call_tool("pulp_control_grant_request", arguments);
        CHECK(refused.find("invalid-arguments") != std::string::npos);
    }
    CHECK(state->grant_requests == 0);
    CHECK(state->session_opens == 0);

    for (const std::string profile : {"inspect-readonly", "observe", "develop"}) {
        const auto result =
            adapter.call_tool("pulp_control_grant_request",
                              R"({"instance_id":"instance-1","profile":")" + profile + R"("})");
        CHECK(choc::json::parse(result)["structuredContent"]["status"].getString() == "granted");
    }
    const auto read =
        adapter.call_tool("pulp_control_grant_request",
                          R"({"instance_id":"instance-1","operation_id":"dev.pulp.state/read@1"})");
    CHECK(choc::json::parse(read)["structuredContent"]["status"].getString() == "granted");
    const auto operation = adapter.call_tool(
        "pulp_control_grant_request",
        R"({"instance_id":"instance-1","operation_id":"dev.pulp.runtime/evaluate@1"})");
    CHECK(operation.find("consent-required") != std::string::npos);
    CHECK(state->grant_authorities ==
          std::vector<std::string>{"profile:inspect-readonly", "profile:observe", "profile:develop",
                                   "operation:dev.pulp.state/read@1",
                                   "operation:dev.pulp.runtime/evaluate@1"});
}

TEST_CASE("control MCP and CLI semantics produce the same canonical service request",
          "[mcp][control][parity][progress][negotiation]") {
    auto state = std::make_shared<FakeState>();
    std::vector<std::string> notifications;
    ControlMcpAdapter adapter(
        factory(state), [&](std::string value) { notifications.push_back(std::move(value)); });
    const auto result =
        adapter.call_tool("pulp_control_state_read", state_read_args(), "progress-1");
    REQUIRE(result.find("\"isError\":true") == std::string::npos);
    REQUIRE(result.find("\"generation\"") != std::string::npos);
    REQUIRE(result.find("\"progress\"") != std::string::npos);
    REQUIRE(result.find("\"phase\"") != std::string::npos);
    REQUIRE(notifications.size() == 1);
    REQUIRE(notifications.front().find("notifications/progress") != std::string::npos);
    REQUIRE(state->grant_requests == 1);
    const auto repeated = adapter.call_tool("pulp_control_state_read", state_read_args());
    REQUIRE(repeated.find("\"isError\":true") == std::string::npos);
    REQUIRE(state->grant_requests == 1);
    REQUIRE(state->offer.has_value());
    REQUIRE(state->offer->mandatory_features == std::vector<std::string>{"receipts"});
    REQUIRE(state->request.has_value());
    CHECK(state->request->client_id == "client-1");
    CHECK(state->request->registration_id == "registration-1");
    CHECK(state->request->grant_id == "grant-1");
    CHECK(state->request->instance_generation == "publication-1");
    CHECK(state->request->operation_id == "dev.pulp.state/read@1");
    CHECK(state->request->operation_version == 1);
    CHECK(control_request_hash(*state->request) == state->request->request_hash);

    for (
        const auto malformed :
        {R"({"instance_id":"instance-1","grant_id":7,"input":{"include_catalog":false,"include_sensitive":false}})",
         R"({"instance_id":"instance-1","request_id":false,"input":{"include_catalog":false,"include_sensitive":false}})",
         R"({"instance_id":"instance-1","timeout_ms":"3000","input":{"include_catalog":false,"include_sensitive":false}})",
         R"({"instance_id":"instance-1","expected_state_generation":"1","input":{"include_catalog":false,"include_sensitive":false}})",
         R"({"instance_id":"instance-1","unexpected":true,"input":{"include_catalog":false,"include_sensitive":false}})"}) {
        const auto rejected = adapter.call_tool("pulp_control_state_read", malformed);
        REQUIRE(rejected.find("invalid-arguments") != std::string::npos);
    }
}

TEST_CASE("control MCP automatic grants map every explicit profile to canonical authority",
          "[mcp][control][grant][profile]") {
    const auto ui_input = [](std::string_view profile) {
        return std::string(R"({"instance_id":"instance-1","profile":")") + std::string(profile) +
               R"(","input":{"kind":"focus","target_id":"root","view_generation":"view-1","event":{"focused":true}}})";
    };

    for (const auto profile : {"inspect-readonly", "observe"}) {
        auto state = std::make_shared<FakeState>();
        ControlMcpAdapter adapter(factory(state));
        adapter.call_tool("pulp_control_ui_input", ui_input(profile));
        INFO(profile);
        REQUIRE(state->grant_authorities ==
                std::vector<std::string>{"operation:dev.pulp.ui/input@1"});
    }

    auto state = std::make_shared<FakeState>();
    ControlMcpAdapter adapter(factory(state));
    adapter.call_tool("pulp_control_ui_input", ui_input("develop"));
    REQUIRE(state->grant_authorities == std::vector<std::string>{"profile:develop"});

    auto invalid_state = std::make_shared<FakeState>();
    ControlMcpAdapter invalid_adapter(factory(invalid_state));
    const auto invalid = invalid_adapter.call_tool("pulp_control_ui_input", ui_input("unknown"));
    REQUIRE(invalid.find("invalid-arguments") != std::string::npos);
    REQUIRE(invalid_state->grant_authorities.empty());
}

TEST_CASE("control MCP timeout is one deadline across the complete operation",
          "[mcp][control][timeout]") {
    auto state = std::make_shared<FakeState>();
    state->timeout_step_advance = std::chrono::milliseconds(10);
    ControlMcpAdapter adapter(factory(state), {}, [state] { return state->timeout_clock; });

    const auto result = adapter.call_tool(
        "pulp_control_state_read",
        R"({"instance_id":"instance-1","timeout_ms":100,"input":{"include_catalog":false,"include_sensitive":false}})");

    REQUIRE(result.find("\"isError\":true") == std::string::npos);
    const std::vector<std::pair<std::string, std::chrono::milliseconds>> expected{
        {"session", std::chrono::milliseconds(100)},
        {"instances", std::chrono::milliseconds(90)},
        {"grant-request", std::chrono::milliseconds(80)},
        {"negotiate", std::chrono::milliseconds(70)},
        {"request", std::chrono::milliseconds(60)}};
    REQUIRE(state->timeout_steps == expected);
}

TEST_CASE("control MCP stops when the shared operation deadline is exhausted",
          "[mcp][control][timeout]") {
    auto state = std::make_shared<FakeState>();
    state->timeout_step_advance = std::chrono::milliseconds(30);
    ControlMcpAdapter adapter(factory(state), {}, [state] { return state->timeout_clock; });

    const auto result = adapter.call_tool(
        "pulp_control_state_read",
        R"({"instance_id":"instance-1","timeout_ms":100,"input":{"include_catalog":false,"include_sensitive":false}})");

    REQUIRE(result.find("\"code\":\"timeout\"") != std::string::npos);
    const std::vector<std::pair<std::string, std::chrono::milliseconds>> expected{
        {"session", std::chrono::milliseconds(100)},
        {"instances", std::chrono::milliseconds(70)},
        {"grant-request", std::chrono::milliseconds(40)},
        {"negotiate", std::chrono::milliseconds(10)}};
    REQUIRE(state->timeout_steps == expected);
    REQUIRE_FALSE(state->request.has_value());
}

TEST_CASE("control MCP cold session cannot reset the inventory budget", "[mcp][control][timeout]") {
    auto state = std::make_shared<FakeState>();
    state->timeout_step_advance = std::chrono::milliseconds(100);
    ControlMcpAdapter adapter(factory(state), {}, [state] { return state->timeout_clock; });

    const auto result = adapter.call_tool(
        "pulp_control_state_read",
        R"({"instance_id":"instance-1","timeout_ms":100,"input":{"include_catalog":false,"include_sensitive":false}})");

    REQUIRE(result.find("\"code\":\"timeout\"") != std::string::npos);
    const std::vector<std::pair<std::string, std::chrono::milliseconds>> expected{
        {"session", std::chrono::milliseconds(100)}};
    REQUIRE(state->timeout_steps == expected);
    REQUIRE_FALSE(state->request.has_value());
}

TEST_CASE("critical MCP operations require broker-owned single-use consent",
          "[mcp][control][consent]") {
    auto state = std::make_shared<FakeState>();
    ControlMcpAdapter adapter(factory(state));
    const auto result = adapter.call_tool(
        "pulp_control_runtime_evaluate",
        R"({"instance_id":"instance-1","input":{"source":"1+1","timeout_ms":10,"idempotency_key":"eval-1"}})");
    REQUIRE(result.find("consent-required") != std::string::npos);
    REQUIRE(result.find("\"broker_owned\":true") != std::string::npos);
    REQUIRE(result.find("\"single_use\":true") != std::string::npos);
    REQUIRE(state->grant_requests == 1);
    REQUIRE_FALSE(state->request.has_value());
}

TEST_CASE("control MCP reports revocation during a call and supports cancellation",
          "[mcp][control][revocation][cancel]") {
    auto state = std::make_shared<FakeState>();
    state->revoke_during_call = true;
    ControlMcpAdapter adapter(factory(state));
    const auto revoked = adapter.call_tool("pulp_control_state_read", state_read_args("grant-1"));
    REQUIRE(revoked.find("\"isError\":true") != std::string::npos);
    REQUIRE(revoked.find("completed_after_revocation") != std::string::npos);

    state->revoke_during_call = false;
    state->block_request = true;
    auto active = std::async(std::launch::async, [&] {
        return adapter.call_tool(
            "pulp_control_state_read",
            R"({"instance_id":"instance-1","request_id":"request-1","grant_id":"grant-1","input":{}})");
    });
    {
        std::unique_lock lock(state->request_mutex);
        REQUIRE(state->request_condition.wait_for(lock, std::chrono::seconds(1),
                                                  [&] { return state->request_started; }));
    }
    const auto opens_before_invalid_cancel = state->session_opens;
    const auto invalid_cancel = adapter.call_tool(
        "pulp_control_cancel",
        R"({"instance_id":"instance-1","request_id":"not-active","reason":"test"})");
    REQUIRE(invalid_cancel.find("request-instance-mismatch") != std::string::npos);
    REQUIRE(state->session_opens == opens_before_invalid_cancel);
    const auto cancelled = adapter.call_tool(
        "pulp_control_cancel",
        R"({"instance_id":"instance-1","request_id":"request-1","reason":"test"})");
    REQUIRE(cancelled.find("\"isError\":true") == std::string::npos);
    REQUIRE(cancelled.find("\"cancellation_accepted\": true") != std::string::npos);
    REQUIRE(cancelled.find("\"state\": \"running\"") != std::string::npos);
    REQUIRE(state->offer.has_value());
    REQUIRE(state->offer->mandatory_features ==
            std::vector<std::string>{"cancellation", "receipts"});
    REQUIRE(active.wait_for(pulp::test::kProgressDeadline) == std::future_status::ready);
    REQUIRE(active.get().find("\"isError\":true") == std::string::npos);
}

TEST_CASE("control MCP resources preserve broker artifact ACLs",
          "[mcp][control][resource][acl][subscription]") {
    auto state = std::make_shared<FakeState>();
    ControlMcpAdapter adapter(factory(state));
    const auto listed = adapter.resources_list_payload();
    REQUIRE(listed.find("pulp-control://instances/instance-1") != std::string::npos);

    const auto allowed =
        adapter.resource_read_payload("pulp-control://artifacts/instance-1/artifact-1");
    REQUIRE(allowed.find("\"blob\":\"YWJj\"") != std::string::npos);
    REQUIRE(state->offer->mandatory_features == std::vector<std::string>{"artifacts", "receipts"});
    state->artifact_chunked = true;
    const auto assembled =
        adapter.resource_read_payload("pulp-control://artifacts/instance-1/artifact-1");
    REQUIRE(assembled.find("\"blob\":\"YWJjZGVm\"") != std::string::npos);
    state->artifact_chunked = false;
    state->artifact_wrong_instance = true;
    const auto mismatched =
        adapter.resource_read_payload("pulp-control://artifacts/instance-1/artifact-1");
    REQUIRE(mismatched.find("artifact-instance-mismatch") != std::string::npos);
    state->artifact_wrong_instance = false;
    state->artifact_allowed = false;
    const auto denied =
        adapter.resource_read_payload("pulp-control://artifacts/instance-1/artifact-1");
    REQUIRE(denied.find("unauthorized") != std::string::npos);
    REQUIRE(denied.find("\"isError\":true") != std::string::npos);
}

TEST_CASE("control MCP reopens an unhealthy long-lived broker session",
          "[mcp][control][session][renewal]") {
    auto state = std::make_shared<FakeState>();
    state->inventory_session_error_once = true;
    ControlMcpAdapter adapter(factory(state));
    const auto expired = adapter.call_tool("pulp_control_instances", "{}");
    REQUIRE(expired.find("session-superseded") != std::string::npos);
    const auto recovered = adapter.call_tool("pulp_control_instances", "{}");
    REQUIRE(recovered.find("\"isError\":true") == std::string::npos);
    REQUIRE(state->session_opens == 2);
}

TEST_CASE("MCP protocol advertises control resources and removed Inspector tools stay absent",
          "[mcp][control][protocol][break]") {
    auto state = std::make_shared<FakeState>();
    set_control_mcp_session_factory_for_test(factory(state));
    const auto initialize = pulp_mcp::server::handle_request(
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{"resources":{"subscribe":true}}}})");
    REQUIRE(initialize.find("\"resources\":{\"subscribe\":false") != std::string::npos);
    const auto tools =
        pulp_mcp::server::handle_request(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})");
    REQUIRE(tools.find("pulp_control_state_read") != std::string::npos);
    REQUIRE(tools.find("pulp_control_gpu_health_read") != std::string::npos);
    REQUIRE(tools.find("pulp_control_runtime_evaluate") != std::string::npos);
    const auto gpu_health = tools.find("\"name\":\"pulp_control_gpu_health_read\"");
    REQUIRE(gpu_health != std::string::npos);
    REQUIRE(tools.find("\"readOnlyHint\":true", gpu_health) != std::string::npos);
    REQUIRE(tools.find("\"idempotentHint\":true", gpu_health) != std::string::npos);
    REQUIRE(tools.find("pulp.gpu-health-read-result.v1", gpu_health) != std::string::npos);
    const auto state_read = tools.find("\"name\":\"pulp_control_state_read\"");
    const auto gesture = tools.find("\"name\":\"pulp_control_state_parameter_gesture\"");
    REQUIRE(tools.find("\"idempotentHint\":true", state_read) < gesture);
    REQUIRE(tools.find("\"idempotentHint\":false", gesture) != std::string::npos);
    for (const auto removed :
         {"pulp_inspect_set_param", "pulp_inspect_evaluate", "pulp_inspect_screenshot"})
        REQUIRE(tools.find(std::string("\"name\":\"") + removed + "\"") == std::string::npos);
    const auto templates = pulp_mcp::server::handle_request(
        R"({"jsonrpc":"2.0","id":3,"method":"resources/templates/list"})");
    REQUIRE(templates.find("pulp-control://instances/{instance_id}") != std::string::npos);
    const auto resource_error = pulp_mcp::server::handle_request(
        R"({"jsonrpc":"2.0","id":5,"method":"resources/read","params":{"uri":"pulp-control://unknown"}})");
    REQUIRE(resource_error.find("\"error\":{") != std::string::npos);
    REQUIRE(resource_error.find("\"result\":") == std::string::npos);
    reset_control_mcp_session_factory_for_test();
}

TEST_CASE("MCP dynamically projects sample-region operations from the control registry",
          "[mcp][control][sample-region][schema]") {
    auto state = std::make_shared<FakeState>();
    set_control_mcp_session_factory_for_test(factory(state));
    const auto tools =
        pulp_mcp::server::handle_request(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    INFO(tools);
    const auto read = tools.find("\"name\":\"pulp_control_graph_sample_region_read\"");
    const auto edit = tools.find("\"name\":\"pulp_control_graph_sample_region_edit\"");
    REQUIRE(read != std::string::npos);
    REQUIRE(edit != std::string::npos);
    REQUIRE(tools.find("dev.pulp.graph/sample-region.read@1", read) != std::string::npos);
    REQUIRE(tools.find("dev.pulp.graph/sample-region.edit@1", edit) != std::string::npos);
    REQUIRE(tools.find("\"additionalProperties\":false", read) != std::string::npos);
    REQUIRE(tools.find("\"additionalProperties\":false", edit) != std::string::npos);
    REQUIRE(tools.find("\"readOnlyHint\":true", read) != std::string::npos);
    REQUIRE(tools.find("\"readOnlyHint\":false", edit) != std::string::npos);
    reset_control_mcp_session_factory_for_test();
}

TEST_CASE("MCP trace compatibility tools use an authorized canonical control session",
          "[mcp][control][trace][authorized]") {
    auto state = std::make_shared<FakeState>();
    pulp_mcp::server::set_trace_control_session_opener_for_test(
        std::make_shared<FakeTraceOpener>(state));
    const auto response = pulp_mcp::server::handle_request(
        R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"pulp_trace_start","arguments":{"categories":["dsp"],"ring_mb":8}}})");
    pulp_mcp::server::set_trace_control_session_opener_for_test({});
    INFO(response);
    REQUIRE(response.find("\"isError\":true") == std::string::npos);
    REQUIRE(response.find("\"active\": true") != std::string::npos);
    REQUIRE(state->request.has_value());
    CHECK(state->request->operation_id == "dev.pulp.trace/session-control@1");
    CHECK(state->request->registration_id == "registration-1");
    CHECK(state->request->grant_id == "grant-1");
}
#endif
