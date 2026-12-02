#include <pulp_tooling/gpu_health/health_result.hpp>

#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <string>
#include <string_view>

namespace gh = pulp::tooling::gpu_health;

namespace {

gh::HealthResult passing_result() {
    gh::HealthResult result;
    result.run_id = "roundtrip";
    result.measured_at_utc = "2026-09-01T07:00:00Z";
    result.render_requested = true;
    result.verdict = gh::Verdict::pass;
    result.health_state = gh::HealthState::healthy;

    gh::ProbeEvidence probe;
    probe.probe_id = "render";
    probe.verdict = gh::Verdict::pass;
    probe.adapter.status = gh::IdentityStatus::authentic;
    probe.adapter.classification = gh::AdapterClass::hardware;
    probe.adapter.backend = "Metal";
    probe.adapter.name = "fixture-adapter";
    probe.measurements.command_submitted = true;
    probe.measurements.readback_completed = true;
    probe.measurements.pixel_output_produced = true;
    probe.measurements.content_floor_passed = true;
    probe.measurements.non_transparent_pixel_count = 64;
    probe.events.push_back({ 0, gh::Stage::render, gh::Verdict::pass,
                             "gpu.render.pass", "bounded fixture render" });
    result.probes.push_back(std::move(probe));
    return result;
}

} // namespace

TEST_CASE("GPU health v2 result round-trips through its closed JSON model",
          "[gpu][doctor][contract]") {
    const auto result = passing_result();
    std::string error;
    REQUIRE(gh::validate(result, &error));

    const auto json = gh::to_json(result, true);
    const auto parsed = gh::from_json(json, &error);
    REQUIRE(parsed.has_value());
    REQUIRE(error.empty());
    REQUIRE(gh::to_json(*parsed) == gh::to_json(result));
}

TEST_CASE("GPU health v2 parser rejects missing and unknown fields",
          "[gpu][doctor][contract]") {
    const auto json = gh::to_json(passing_result());
    std::string error;

    auto missing = json;
    const auto key = missing.find("\"run_id\":\"roundtrip\",");
    REQUIRE(key != std::string::npos);
    missing.erase(key, std::string("\"run_id\":\"roundtrip\",").size());
    REQUIRE_FALSE(gh::from_json(missing, &error).has_value());
    REQUIRE(error.find("run_id") != std::string::npos);

    auto unknown = json;
    unknown.insert(unknown.find('{') + 1, "\"unexpected\":true,");
    REQUIRE_FALSE(gh::from_json(unknown, &error).has_value());
    REQUIRE(error.find("unknown member") != std::string::npos);
}

TEST_CASE("GPU health parser refuses a document that is not an object", "[gpu][doctor][contract]") {
    // A CLI that printed nothing, or anything but an object, is malformed
    // evidence: the parser reports it rather than throwing at its caller.
    for (const std::string_view text : {"", "[]", "3", "\"pass\"", "null"}) {
        INFO(text);
        std::string error;
        std::optional<gh::HealthResult> parsed;
        REQUIRE_NOTHROW(parsed = gh::from_json(text, &error));
        REQUIRE_FALSE(parsed.has_value());
        REQUIRE_FALSE(error.empty());
    }
}

TEST_CASE("GPU health v2 rejects unsupported identity and evidence claims",
          "[gpu][doctor][contract]") {
    std::string error;

    auto unverified_hardware = passing_result();
    unverified_hardware.probes[0].adapter.status = gh::IdentityStatus::unverified;
    REQUIRE_FALSE(gh::validate(unverified_hardware, &error));
    REQUIRE(error.find("hardware") != std::string::npos);

    auto null_pass = passing_result();
    null_pass.probes[0].adapter.classification = gh::AdapterClass::null_adapter;
    REQUIRE_FALSE(gh::validate(null_pass, &error));
    REQUIRE(error.find("null adapter") != std::string::npos);

    auto reordered = passing_result();
    reordered.probes[0].events[0].sequence = 1;
    REQUIRE_FALSE(gh::validate(reordered, &error));
    REQUIRE(error.find("contiguous") != std::string::npos);

    auto compute_without_oracle = passing_result();
    compute_without_oracle.probes[0].events[0].stage = gh::Stage::compute;
    compute_without_oracle.probes[0].events[0].code = "gpu.compute.pass";
    REQUIRE_FALSE(gh::validate(compute_without_oracle, &error));
    REQUIRE(error.find("compute") != std::string::npos);

    auto wrong_code_binding = passing_result();
    wrong_code_binding.probes[0].events[0].code = "gpu.readback.pass";
    REQUIRE_FALSE(gh::validate(wrong_code_binding, &error));
    REQUIRE(error.find("registered stage") != std::string::npos);

    auto unknown_code = passing_result();
    unknown_code.probes[0].events[0].code = "gpu.render.renamed";
    REQUIRE_FALSE(gh::validate(unknown_code, &error));
    REQUIRE(error.find("not registered") != std::string::npos);

    auto malformed_time = passing_result();
    malformed_time.measured_at_utc = "2026-09-01T07:00:00+01:00";
    REQUIRE_FALSE(gh::validate(malformed_time, &error));
    REQUIRE(error.find("measured_at_utc") != std::string::npos);

    auto leap_day = passing_result();
    leap_day.measured_at_utc = "2000-02-29T23:59:59Z";
    REQUIRE(gh::validate(leap_day, &error));

    for (const std::string_view impossible : {
             "0000-01-01T00:00:00Z", "1900-02-29T00:00:00Z",
             "2023-02-29T00:00:00Z",
             "2024-02-30T00:00:00Z", "2026-04-31T00:00:00Z",
             "2026-13-01T00:00:00Z", "2026-01-01T24:00:00Z",
             "2026-01-01T00:60:00Z", "2026-01-01T00:00:60Z",
         }) {
        auto invalid_time = passing_result();
        invalid_time.measured_at_utc = impossible;
        INFO(impossible);
        REQUIRE_FALSE(gh::validate(invalid_time, &error));
        REQUIRE(error.find("measured_at_utc") != std::string::npos);
    }
}

TEST_CASE("GPU health v1 remains a closed timestamp-free compatibility shape",
          "[gpu][doctor][contract]") {
    auto v1 = passing_result();
    v1.schema = gh::kSchemaV1;
    v1.version = gh::kVersionV1;
    v1.measured_at_utc.clear();
    std::string error;
    REQUIRE(gh::validate(v1, &error));
    const auto json = gh::to_json(v1);
    REQUIRE(json.find("measured_at_utc") == std::string::npos);
    const auto parsed = gh::from_json(json, &error);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->schema == gh::kSchemaV1);
    REQUIRE(parsed->version == gh::kVersionV1);
    REQUIRE(parsed->measured_at_utc.empty());

    auto injected = json;
    injected.insert(injected.find("\"render_requested\""),
                    "\"measured_at_utc\":\"2026-09-01T07:00:00Z\",");
    REQUIRE_FALSE(gh::from_json(injected, &error).has_value());
    REQUIRE(error.find("unknown member") != std::string::npos);
}

TEST_CASE("GPU health v2 requires its machine measurement timestamp",
          "[gpu][doctor][contract]") {
    auto v2 = passing_result();
    v2.measured_at_utc.clear();
    std::string error;
    REQUIRE_FALSE(gh::validate(v2, &error));
    REQUIRE(error.find("measured_at_utc") != std::string::npos);

    auto json = gh::to_json(passing_result());
    const auto begin = json.find("\"measured_at_utc\":");
    REQUIRE(begin != std::string::npos);
    const auto end = json.find(',', begin);
    REQUIRE(end != std::string::npos);
    json.erase(begin, end - begin + 1);
    REQUIRE_FALSE(gh::from_json(json, &error).has_value());
    REQUIRE(error.find("measured_at_utc") != std::string::npos);
}

TEST_CASE("Vellum-mode doctor gpu combines the compute verdict with Vellum's status",
          "[gpu][doctor][contract][vellum]") {
    using gh::Verdict;
    // Every compute verdict against every vellum diagnose-gpu status:
    // 0 pass, 1 or 5 failed, 4 unavailable, 2 no Vellum CLI.
    struct Case {
        std::optional<Verdict> compute;
        int vellum;
        int expected;
    };
    const Case cases[] = {
        {Verdict::pass, 0, 0},        {Verdict::pass, 4, 2},
        {Verdict::pass, 5, 1},        {Verdict::pass, 1, 1},
        {Verdict::pass, 2, 2},
        {Verdict::fail, 0, 1},        {Verdict::fail, 4, 1},
        {Verdict::fail, 5, 1},        {Verdict::fail, 1, 1},
        {Verdict::fail, 2, 1},
        {Verdict::unavailable, 0, 2}, {Verdict::unavailable, 4, 2},
        {Verdict::unavailable, 5, 1}, {Verdict::unavailable, 1, 1},
        {Verdict::unavailable, 2, 2},
        {Verdict::unverified, 0, 2},  {Verdict::unverified, 4, 2},
        {Verdict::unverified, 5, 1},  {std::nullopt, 0, 2},
        {std::nullopt, 4, 2},         {std::nullopt, 5, 1},
    };
    for (const auto& c : cases) {
        INFO("compute=" << (c.compute ? std::string(gh::to_string(*c.compute))
                                      : std::string("absent"))
                        << " vellum=" << c.vellum);
        REQUIRE(gh::vellum_mode_doctor_exit(c.compute, c.vellum) == c.expected);
    }
    static_assert(gh::vellum_mode_doctor_exit(Verdict::pass, 0) == 0);
    static_assert(gh::vellum_mode_doctor_exit(Verdict::fail, 4) == 1);
}
