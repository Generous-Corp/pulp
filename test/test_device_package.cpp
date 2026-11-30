#include <catch2/catch_test_macros.hpp>
#include <pulp/device/package.hpp>

#include <string>

namespace {
const char* valid = R"json({
  "schemaVersion": 1, "revision": "r1", "id": "org.pulp.fixture.panel1", "packageVersion": "1.0.0", "minSdk": "0.0.0",
  "model": {"manufacturer": "Pulp", "name": "Panel"},
  "identity": {"mode": "manual", "evidence": "synthetic-only"},
  "parameters": [{"id": "cutoff", "unit": "midi", "domain": {"kind": "integer", "min": 0, "max": 127, "step": 1}, "send": {"kind": "cc7", "number": 74}}, {"id": "mode", "domain": {"kind": "enum", "values": ["poly", "mono"]}, "send": {"kind": "nrpn", "number": 12, "channel": 2}}],
  "operations": [{"id": "parameter.send", "effect": "volatile", "maxFrames": 1, "maxBytes": 3, "deadlineMs": 50, "minimumGapMs": 0}],
  "source": {"kind": "fixture", "origin": "local", "license": "MIT", "importerVersion": "1"}
})json";
}

TEST_CASE("device package parses bounded descriptors", "[device][package]") {
    auto result = pulp::device::parse_package(valid);
    REQUIRE(result);
    CHECK(result.value().parameters.size() == 2);
    CHECK(result.value().parameters[0].send.kind == pulp::device::MappingKind::cc7);
    CHECK(result.value().parameters[0].send.number == 74);
    CHECK(result.value().parameters[1].domain.kind == pulp::device::DomainKind::enumeration);
    CHECK(result.value().parameters[1].send.kind == pulp::device::MappingKind::nrpn);
    CHECK(result.value().parameters[1].send.number == 12);
    CHECK(result.value().operations[0].effect == "volatile");
}

TEST_CASE("device package rejects corrupt and ambiguous declarations", "[device][package]") {
    auto corrupt = pulp::device::parse_package("{");
    REQUIRE_FALSE(corrupt);
    CHECK(corrupt.error().code == pulp::device::PackageErrorCode::invalid_json);

    std::string unknown(valid);
    unknown.insert(unknown.find("\"source\""), "\"network\":{},");
    auto unknown_result = pulp::device::parse_package(unknown);
    REQUIRE_FALSE(unknown_result);
    CHECK(unknown_result.error().code == pulp::device::PackageErrorCode::unknown_field);

    std::string duplicate(valid);
    const auto first = duplicate.find("\"id\": \"cutoff\"");
    duplicate.insert(first,
                     "{\"id\": \"cutoff\", \"domain\": {\"kind\": \"integer\", \"min\": 0, "
                     "\"max\": 1, \"step\": 1}, \"send\": {\"kind\": \"cc7\", \"number\": 1}},");
    auto duplicate_result = pulp::device::parse_package(duplicate);
    REQUIRE_FALSE(duplicate_result);
    const bool duplicate_rejected =
        duplicate_result.error().code == pulp::device::PackageErrorCode::duplicate_id ||
        duplicate_result.error().code == pulp::device::PackageErrorCode::invalid_json;
    CHECK(duplicate_rejected);
}

TEST_CASE("device package rejects oversize documents", "[device][package]") {
    pulp::device::DevicePackageLimits limits;
    limits.max_document_bytes = 8;
    auto result = pulp::device::parse_package(valid, limits);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == pulp::device::PackageErrorCode::document_too_large);

    auto control = pulp::device::parse_package(valid);
    REQUIRE(control);
}
