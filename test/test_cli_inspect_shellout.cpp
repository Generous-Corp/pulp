// Focused shell-out coverage for the reduced `pulp inspect` surface.

#include "test_cli_shellout_helpers.hpp"
#include "../tools/cli/control_operation_deadline.hpp"
#include "../tools/cli/control_status_explain.hpp"
#include "../tools/cli/control_target_capabilities.hpp"
#include "../tools/cli/control_vellum_guidance.hpp"

#include <catch2/catch_test_macros.hpp>

#include <choc/text/choc_JSON.h>

#include <cstdint>
#include <filesystem>
#include <string>

namespace fs = std::filesystem;
using namespace pulp_test_cli;

TEST_CASE("control status explanation does not infer operation gates from registration",
          "[cli][inspect][control][status]") {
    const auto terms = pulp::cli::control::status_permission_terms();
    const auto json = choc::json::toString(terms, false);
    for (const char* term :
         {"implemented", "built", "host_available", "activated", "session_live"}) {
        CHECK(terms[term].getString() == "not_evaluated");
        CHECK(json.find(std::string{"\""} + term + "\": \"satisfied\"") ==
              std::string::npos);
    }
    CHECK(terms["policy_eligible"].getString() == "evaluated_at_call_time");
    CHECK(terms["client_granted"].getString() == "grant_required");

    const auto text = pulp::cli::control::status_authority_explanation;
    CHECK(text.find("operation-dependent terms were not evaluated") != std::string_view::npos);
    CHECK(text.find("live and built") == std::string_view::npos);
}

TEST_CASE("control knows what an instance does not declare before asking for a grant",
          "[cli][inspect][control]") {
    using pulp::cli::control::target_declares;
    // Part of a profile, without the UI operations.
    const auto part = choc::json::parse(
        R"({"capabilities":["dev.pulp.instance/read@1","dev.pulp.state/read@1"]})");
    CHECK(target_declares(part, "dev.pulp.state/read@1"));
    CHECK_FALSE(target_declares(part, "dev.pulp.ui/capture@1"));
    CHECK_FALSE(target_declares(choc::json::parse(R"({"capabilities":[]})"),
                                "dev.pulp.state/read@1"));
    // A broker that does not list them leaves the decision to the broker.
    CHECK(target_declares(choc::json::parse("{}"), "dev.pulp.ui/capture@1"));
}

TEST_CASE("control refusals name Vellum's gaps and the way back",
          "[cli][inspect][control][vellum]") {
    using pulp::cli::control::explain_refusal;
    for (const auto operation : pulp::cli::control::kVellumControlGaps)
        for (const char* code : {"capability-unavailable", "not_built"}) {
            const auto text = explain_refusal(true, operation, code, "none of the profile");
            INFO(operation << " " << code);
            CHECK(text.starts_with("none of the profile. "));
            CHECK(text.find(operation) != std::string::npos);
            CHECK(text.find("may come from Vellum mode") != std::string::npos);
            CHECK(text.find("/issues/13175") != std::string::npos);
            // No plug-in can declare GPU health, so rebuilding one is no way back.
            const bool rebuild = operation != "dev.pulp.gpu/health.read@1";
            CHECK((text.find("-DPULP_UI_FROM_VELLUM_IN_TREE=OFF") != std::string::npos) ==
                  rebuild);
            CHECK((text.find("a plug-in never does") != std::string::npos) == !rebuild);
        }
    // Pulp's own UI, another reason for the refusal, or an operation the
    // Vellum mode serves: the target's own words, unchanged.
    CHECK(explain_refusal(false, "dev.pulp.ui/capture@1", "not_built", "why") == "why");
    CHECK(explain_refusal(true, "dev.pulp.ui/capture@1", "consent-required", "why") == "why");
    CHECK(explain_refusal(true, "dev.pulp.state/read@1", "not_built", "why") == "why");
}

TEST_CASE("control operation deadline spends one deterministic wall-clock budget",
          "[cli][inspect][control][timeout]") {
    using Deadline = pulp::cli::control::OperationDeadline;
    using namespace std::chrono_literals;

    const Deadline::Clock::time_point started{10s};
    const Deadline deadline(3s, started);
    CHECK(deadline.remaining(started) == 3000ms);
    CHECK(deadline.remaining(started + 400ms) == 2600ms);
    CHECK(deadline.remaining(started + 1250ms) == 1750ms);
    CHECK(deadline.remaining(started + 2999500us) == 1ms);
    CHECK(deadline.remaining(started + 3s) == 0ms);
    CHECK(deadline.remaining(started + 4s) == 0ms);

    const std::chrono::system_clock::time_point system_started{20s};
    CHECK(deadline.unix_deadline_ms(system_started, started) == 23000);
    CHECK(deadline.unix_deadline_ms(system_started + 1250ms, started + 1250ms) == 23000);
}

TEST_CASE("pulp control capabilities reads the frozen registry with no live instance",
          "[cli][shellout][inspect][control][capabilities]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    ScopedEnvVar update_disabled("PULP_UPDATE_CHECK_DISABLED");
    update_disabled.set("1");

    const auto machine = run_pulp({"control", "capabilities", "--json"}, 10000);
    INFO(machine.stderr_output);
    REQUIRE_FALSE(machine.timed_out);
    REQUIRE(machine.exit_code == 0);
    const auto registry = choc::json::parse(machine.stdout_output);
    CHECK(registry["schema"].getString() == "dev.pulp.control/registry@1");
    CHECK(registry["schema_version"].getInt64() == 1);
    const auto capabilities = registry["capabilities"];
    REQUIRE(capabilities.size() > 0);

    bool saw_state_read = false;
    for (std::uint32_t index = 0; index < capabilities.size(); ++index) {
        const auto capability = capabilities[index];
        // The registry is the offline answer to "how do I call this": the
        // gating terms and both schema bodies must survive the projection.
        CHECK_FALSE(capability["id"].getString().empty());
        CHECK_FALSE(capability["risk"].getString().empty());
        CHECK_FALSE(capability["executor"].getString().empty());
        if (capability["id"].getString() != "dev.pulp.state/read@1")
            continue;
        saw_state_read = true;
        const auto operation = capability["operation"];
        CHECK(operation["id"].getString() == "dev.pulp.state/read@1");
        CHECK(operation["result_kind"].getString() == "response");
        CHECK(operation["input_schema"].isObject());
        CHECK(operation["output_schema"].isObject());
        CHECK(operation["input_schema_digest"].getString().size() == 64);
    }
    CHECK(saw_state_read);
    // Negative control for the loop above: a capability the registry has never
    // declared must not be reported present by the same walk.
    bool saw_absent_capability = false;
    for (std::uint32_t index = 0; index < capabilities.size(); ++index) {
        if (capabilities[index]["id"].getString() == "dev.pulp.nonexistent/read@1")
            saw_absent_capability = true;
    }
    CHECK_FALSE(saw_absent_capability);

    const auto human = run_pulp({"control", "capabilities"}, 10000);
    INFO(human.stderr_output);
    REQUIRE_FALSE(human.timed_out);
    REQUIRE(human.exit_code == 0);
    CHECK(human.stdout_output.find("dev.pulp.state/read@1 (state.read)") != std::string::npos);
    CHECK(human.stdout_output.find("operation dev.pulp.state/read@1 -> response") !=
          std::string::npos);
    CHECK(human.stdout_output.find("profiles: observe develop") != std::string::npos);
    CHECK(human.stdout_output.find("not a grant") != std::string::npos);

    const auto rejected = run_pulp({"control", "capabilities", "--instance", "wrong"}, 10000);
    REQUIRE_FALSE(rejected.timed_out);
    CHECK(rejected.exit_code == 2);
    CHECK(rejected.stderr_output.find("capabilities accepts only --json") != std::string::npos);
}

TEST_CASE("pulp control profiles is canonical and inspect profiles is a dated alias",
          "[cli][shellout][inspect][control][profiles]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    ScopedEnvVar update_disabled("PULP_UPDATE_CHECK_DISABLED");
    update_disabled.set("1");

    const auto canonical = run_pulp({"control", "profiles", "--json"}, 10000);
    INFO(canonical.stderr_output);
    REQUIRE_FALSE(canonical.timed_out);
    REQUIRE(canonical.exit_code == 0);
    const auto profiles_json = choc::json::parse(canonical.stdout_output);
    CHECK(profiles_json["schemaVersion"].getInt64() == 1);
    REQUIRE(profiles_json["profiles"].size() == 3);
    CHECK(profiles_json["profiles"][0]["id"].getString() == "off");
    CHECK(profiles_json["profiles"][1]["id"].getString() == "observe");
    CHECK(profiles_json["profiles"][2]["id"].getString() == "develop");

    const auto alias = run_pulp({"inspect", "profiles", "--json"}, 10000);
    INFO(alias.stderr_output);
    REQUIRE_FALSE(alias.timed_out);
    REQUIRE(alias.exit_code == 0);
    CHECK(alias.stdout_output == canonical.stdout_output);
    CHECK(alias.stderr_output.find("deprecated; use `pulp control profiles`") !=
          std::string::npos);
    CHECK(alias.stderr_output.find("Pulp 0.800.0 on 2026-10-01") != std::string::npos);

    const auto human = run_pulp({"control", "profiles"}, 10000);
    REQUIRE_FALSE(human.timed_out);
    REQUIRE(human.exit_code == 0);
    CHECK(human.stdout_output.find("off\n") != std::string::npos);
    CHECK(human.stdout_output.find("observe\n") != std::string::npos);
    CHECK(human.stdout_output.find("develop\n") != std::string::npos);

    const auto rejected = run_pulp({"control", "profiles", "--instance", "wrong"}, 10000);
    REQUIRE_FALSE(rejected.timed_out);
    CHECK(rejected.exit_code == 2);
    CHECK(rejected.stderr_output.find("profiles accepts only --json") != std::string::npos);

    const auto rejected_default_params =
        run_pulp({"control", "profiles", "--params", "{}"}, 10000);
    REQUIRE_FALSE(rejected_default_params.timed_out);
    CHECK(rejected_default_params.exit_code == 2);
}

TEST_CASE("pulp inspect rejects retired authority and arbitrary commands",
          "[cli][shellout][inspect][authority]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    ScopedEnvVar update_disabled("PULP_UPDATE_CHECK_DISABLED");
    update_disabled.set("1");

    for (const char* retired : {"list", "capabilities", "doctor"}) {
        const auto result = run_pulp({"inspect", retired}, 10000);
        INFO(retired << ": " << result.stderr_output);
        REQUIRE_FALSE(result.timed_out);
        CHECK(result.exit_code == 2);
        CHECK(result.stderr_output.find("unknown inspect command") != std::string::npos);
    }

    for (const char* selector :
         {"--host", "--port", "--session", "--publication", "--output"}) {
        const auto result = run_pulp({"inspect", selector}, 10000);
        INFO(selector << ": " << result.stderr_output);
        REQUIRE_FALSE(result.timed_out);
        CHECK(result.exit_code == 2);
        CHECK(result.stderr_output.find("unknown inspect argument") != std::string::npos);
    }

    const auto unpaired_instance = run_pulp({"inspect", "--instance", "instance-a"}, 10000);
    REQUIRE_FALSE(unpaired_instance.timed_out);
    CHECK(unpaired_instance.exit_code == 2);
    CHECK(unpaired_instance.stderr_output.find("--instance requires the private canonical Trace bridge") !=
          std::string::npos);

    const auto arbitrary = run_pulp(
        {"inspect", "--command", "Runtime.evaluate", "--params", "{}"}, 10000);
    REQUIRE_FALSE(arbitrary.timed_out);
    CHECK(arbitrary.exit_code == 2);
    CHECK(arbitrary.stderr_output.find("accepts only Trace.startSession or Trace.stopSession") !=
          std::string::npos);

    const auto missing_command_value = run_pulp({"inspect", "--command"}, 10000);
    REQUIRE_FALSE(missing_command_value.timed_out);
    CHECK(missing_command_value.exit_code == 2);
    CHECK(missing_command_value.stderr_output.find("--command requires a value") !=
          std::string::npos);

    const auto unpaired_params = run_pulp({"inspect", "--params", "{}"}, 10000);
    REQUIRE_FALSE(unpaired_params.timed_out);
    CHECK(unpaired_params.exit_code == 2);
    CHECK(unpaired_params.stderr_output.find("--params requires --command") !=
          std::string::npos);
}

TEST_CASE("pulp control validates bounded operation deadlines before connecting",
          "[cli][shellout][inspect][control][timeout]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    ScopedEnvVar update_disabled("PULP_UPDATE_CHECK_DISABLED");
    update_disabled.set("1");

    for (const char* invalid : {"0", "300001", "1.5", "not-a-number"}) {
        const auto result = run_pulp(
            {"control", "call", "--instance", "exact", "dev.pulp.state/read@1",
             "--timeout-ms", invalid},
            30000);
        INFO(invalid << ": " << result.stderr_output);
        REQUIRE_FALSE(result.timed_out);
        CHECK(result.exit_code == 2);
        CHECK(result.stderr_output.find("--timeout-ms must be an integer from 1 to 300000") !=
              std::string::npos);
    }

    const auto wrong_verb =
        run_pulp({"control", "profiles", "--timeout-ms", "5000"}, 30000);
    REQUIRE_FALSE(wrong_verb.timed_out);
    CHECK(wrong_verb.exit_code == 2);
    CHECK(wrong_verb.stderr_output.find("--timeout-ms is valid only for call or watch") !=
          std::string::npos);
}

TEST_CASE("pulp inspect canonical Trace bridge is narrow and default denied",
          "[cli][shellout][inspect][trace][control]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    ScopedEnvVar update_disabled("PULP_UPDATE_CHECK_DISABLED");
    update_disabled.set("1");

    for (const char* method : {"Trace.startSession", "Trace.stopSession"}) {
        const auto result =
            run_pulp({"inspect", "--command", method, "--params", "{}"}, 10000);
        INFO(method << ": " << result.stderr_output);
        REQUIRE_FALSE(result.timed_out);
        CHECK(result.exit_code == 1);
        CHECK(result.stderr_output.find("control_session_unavailable") != std::string::npos);

        const auto exact = run_pulp(
            {"inspect", "--command", method, "--params", "{}", "--instance", "instance-a"},
            10000);
        INFO(method << " exact: " << exact.stderr_output);
        REQUIRE_FALSE(exact.timed_out);
        CHECK(exact.exit_code == 1);
        CHECK(exact.stderr_output.find("unknown inspect argument") == std::string::npos);
    }
}

TEST_CASE("pulp inspect audit is read only and fails closed before activation",
          "[cli][shellout][inspect][audit]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }

    ScopedEnvVar update_disabled("PULP_UPDATE_CHECK_DISABLED");
    update_disabled.set("1");

    const auto help = run_pulp({"inspect", "audit", "--help"}, 10000);
    REQUIRE_FALSE(help.timed_out);
    REQUIRE(help.exit_code == 0);
    CHECK(help.stdout_output.find("audit ARTIFACT [--json]") != std::string::npos);

    const auto missing_argument = run_pulp({"inspect", "audit"}, 10000);
    REQUIRE_FALSE(missing_argument.timed_out);
    REQUIRE(missing_argument.exit_code == 2);
    CHECK(missing_argument.stderr_output.find("requires ARTIFACT") != std::string::npos);

    const auto temp = unique_temp_dir("pulp-cli-inspect-audit");
    const auto absent = temp / "not-an-artifact";
    const auto blocked = run_pulp({"inspect", "audit", absent.string(), "--json"}, 10000);
    REQUIRE_FALSE(blocked.timed_out);
    REQUIRE(blocked.exit_code == 1);
    const auto result = choc::json::parse(blocked.stdout_output);
    CHECK(result["schema"].getString() == "pulp.control.audit.v1");
    CHECK_FALSE(result["ok"].getBool());
    CHECK(result["verdict"].getString() == "block");
    CHECK_FALSE(fs::exists(absent));
    fs::remove_all(temp);
}
