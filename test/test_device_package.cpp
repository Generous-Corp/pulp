#include <catch2/catch_test_macros.hpp>
#include <pulp/device/package.hpp>

#include "support/unique_temp_dir.hpp"

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

namespace {
namespace fs = std::filesystem;
using pulp::device::DevicePackage;
using pulp::device::DevicePackageLimits;
using pulp::device::load_package;
using pulp::device::PackageError;
using pulp::device::PackageErrorCode;
using pulp::device::parse_package;

constexpr std::string_view valid = R"json({
  "schemaVersion": 1, "revision": "r1", "id": "org.pulp.fixture.panel1", "packageVersion": "1.0.0", "minSdk": "0.0.0",
  "model": {"manufacturer": "Pulp", "name": "Panel"},
  "identity": {"mode": "manual", "evidence": "synthetic-only"},
  "parameters": [
    {"id": "cutoff", "unit": "midi", "domain": {"kind": "integer", "min": 0, "max": 127, "step": 1}, "send": {"kind": "cc7", "number": 74}},
    {"id": "mode", "domain": {"kind": "enum", "values": ["poly", "mono"]}, "send": {"kind": "nrpn", "number": 12, "channel": 2}}
  ],
  "operations": [
    {"id": "parameter.send", "effect": "volatile", "maxFrames": 1, "maxBytes": 3, "deadlineMs": 50, "minimumGapMs": 0},
    {"id": "parameter.read", "effect": "read-only", "maxFrames": 4, "maxBytes": 12, "deadlineMs": 80, "minimumGapMs": 0}
  ],
  "source": {"kind": "fixture", "origin": "local", "license": "MIT", "importerVersion": "1"}
})json";

std::string replace_in_document(std::string_view from, std::string_view to) {
    std::string document(valid);
    const auto offset = document.find(from);
    CAPTURE(from);
    REQUIRE(offset != std::string::npos);
    document.replace(offset, from.size(), to);
    return document;
}

void check_error(const pulp::runtime::Result<DevicePackage, PackageError>& result,
                 PackageErrorCode code, std::string_view path) {
    REQUIRE_FALSE(result);
    CHECK(result.error().code == code);
    CHECK(result.error().path == path);
}

struct PackageFileFixture {
    fs::path directory = pulp::test::make_unique_temp_dir("pulp-device-package", ".");
    fs::path file = directory / "panel.json";

    PackageFileFixture() {
        std::ofstream stream(file, std::ios::binary);
        stream << valid;
        stream.close();
        REQUIRE(stream);
    }

    ~PackageFileFixture() {
        std::error_code ec;
        fs::remove_all(directory, ec);
    }
};
} // namespace

TEST_CASE("device package parses bounded descriptors", "[device][package]") {
    auto result = parse_package(valid);
    REQUIRE(result);
    REQUIRE(result.value().parameters.size() == 2);
    CHECK(result.value().parameters[0].send.kind == pulp::device::MappingKind::cc7);
    CHECK(result.value().parameters[0].send.number == 74);
    CHECK(result.value().parameters[1].domain.kind == pulp::device::DomainKind::enumeration);
    CHECK(result.value().parameters[1].send.kind == pulp::device::MappingKind::nrpn);
    CHECK(result.value().parameters[1].send.number == 12);
    REQUIRE(result.value().operations.size() == 2);
    CHECK(result.value().operations[0].effect == "volatile");
    CHECK(result.value().operations[1].effect == "read-only");
}

TEST_CASE("device package rejects corrupt and unknown declarations", "[device][package]") {
    check_error(parse_package("{"), PackageErrorCode::invalid_json, "/");
    const auto unknown = replace_in_document(R"("source":)", R"("network": {}, "source":)");
    check_error(parse_package(unknown), PackageErrorCode::unknown_field, "/network");
    const auto script = replace_in_document(R"("effect": "volatile")",
                                            R"("script": "return 1", "effect": "volatile")");
    check_error(parse_package(script), PackageErrorCode::unknown_field, "/operations/0");
}

TEST_CASE("device package bounds JSON container nesting before decoding", "[device][package]") {
    constexpr std::size_t max_depth = 32;
    const auto nested_array = [](std::size_t depth) {
        return R"({"id":"\\","nested":)" + std::string(depth - 1, '[') + "0" +
               std::string(depth - 1, ']') + "}";
    };
    check_error(parse_package(nested_array(max_depth)), PackageErrorCode::unknown_field, "/nested");
    check_error(parse_package(nested_array(max_depth + 1)), PackageErrorCode::budget_exceeded, "/");

    std::string nested_objects;
    for (std::size_t i = 0; i <= max_depth; ++i)
        nested_objects += R"({"nested":)";
    nested_objects += "0" + std::string(max_depth + 1, '}');
    check_error(parse_package(nested_objects), PackageErrorCode::budget_exceeded, "/");
}

TEST_CASE("device package ignores JSON delimiters in strings when counting nesting",
          "[device][package]") {
    const auto delimiters = std::string(64, '[') + std::string(64, '{');
    const auto document = replace_in_document(R"("Panel")", R"("\")" + delimiters + R"(\\")");
    const auto parsed = parse_package(document);
    REQUIRE(parsed);
    CHECK(parsed.value().model.name == "\"" + delimiters + "\\");
}

TEST_CASE("device package parses only the given JSON bytes", "[device][package]") {
    const auto unicode = replace_in_document(R"("Panel")", "\"Pan\xC3\xA9l\"");
    const auto parsed = parse_package(unicode);
    REQUIRE(parsed);
    CHECK(parsed.value().model.name == "Pan\xC3\xA9l");

    check_error(parse_package(valid.substr(0, valid.size() - 1)), PackageErrorCode::invalid_json,
                "/");
    check_error(parse_package(std::string(valid) + '\0'), PackageErrorCode::invalid_json, "/");
    for (const auto overlong : {"\xC1\x81", "\xE0\x81\x81", "\xF0\x80\x81\x81"}) {
        check_error(
            parse_package(replace_in_document(R"("Panel")", "\"" + std::string(overlong) + "\"")),
            PackageErrorCode::invalid_json, "/");
    }
}

TEST_CASE("device package rejects duplicate descriptor IDs", "[device][package]") {
    REQUIRE(parse_package(valid));

    SECTION("parameter IDs") {
        const auto duplicate = replace_in_document(R"("id": "mode")", R"("id": "cutoff")");
        check_error(parse_package(duplicate), PackageErrorCode::duplicate_id, "/parameters/1/id");
    }
    SECTION("operation IDs") {
        const auto duplicate =
            replace_in_document(R"("id": "parameter.read")", R"("id": "parameter.send")");
        check_error(parse_package(duplicate), PackageErrorCode::duplicate_id, "/operations/1/id");
    }
}

TEST_CASE("device package rejects unsupported schema versions and unsafe IDs",
          "[device][package]") {
    SECTION("unsupported major version") {
        for (const auto version : {"0", "2"}) {
            CAPTURE(version);
            const auto document = replace_in_document(
                R"("schemaVersion": 1)", std::string(R"("schemaVersion": )") + version);
            check_error(parse_package(document), PackageErrorCode::invalid_value, "/schemaVersion");
        }
        const auto wrong_type =
            replace_in_document(R"("schemaVersion": 1)", R"("schemaVersion": "1")");
        check_error(parse_package(wrong_type), PackageErrorCode::wrong_type, "/schemaVersion");
    }
    SECTION("unsafe revision and package IDs") {
        check_error(parse_package(replace_in_document(R"("r1")", R"("r/1")")),
                    PackageErrorCode::invalid_value, "/revision");
        check_error(
            parse_package(replace_in_document(R"("org.pulp.fixture.panel1")", R"("panel/1")")),
            PackageErrorCode::invalid_value, "/id");
    }
    SECTION("unsafe parameter and operation IDs") {
        check_error(parse_package(replace_in_document(R"("cutoff")", R"("cut/off")")),
                    PackageErrorCode::invalid_value, "/parameters/0/id");
        check_error(
            parse_package(replace_in_document(R"("parameter.send")", R"("parameter/send")")),
            PackageErrorCode::invalid_value, "/operations/0/id");
    }
}

TEST_CASE("device package enforces MIDI mapping wire ranges", "[device][package]") {
    constexpr std::string_view send = R"("kind": "cc7", "number": 74)";

    SECTION("address upper bounds") {
        struct MappingRange {
            std::string_view kind;
            int maximum;
        };
        for (const auto& range : {MappingRange{"cc7", 127}, MappingRange{"cc14", 31},
                                  MappingRange{"rpn", 16383}, MappingRange{"nrpn", 16383}}) {
            CAPTURE(range.kind, range.maximum);
            const auto prefix =
                std::string(R"("kind": ")") + std::string(range.kind) + R"(", "number": )";
            REQUIRE(
                parse_package(replace_in_document(send, prefix + std::to_string(range.maximum))));
            check_error(parse_package(
                            replace_in_document(send, prefix + std::to_string(range.maximum + 1))),
                        PackageErrorCode::invalid_value, "/parameters/0/send/number");
        }
    }
    SECTION("address lower bound and mapping vocabulary") {
        check_error(parse_package(replace_in_document(send, R"("kind": "cc7", "number": -1)")),
                    PackageErrorCode::invalid_value, "/parameters/0/send/number");
        check_error(parse_package(replace_in_document(send, R"("kind": "sysex", "number": 74)")),
                    PackageErrorCode::invalid_value, "/parameters/0/send/kind");
    }
    SECTION("channel bounds") {
        for (const auto field : {R"("channel": 1)", R"("channel": 16)"}) {
            CAPTURE(field);
            REQUIRE(parse_package(replace_in_document(R"("channel": 2)", field)));
        }
        for (const auto field : {R"("channel": 0)", R"("channel": 17)"}) {
            CAPTURE(field);
            check_error(parse_package(replace_in_document(R"("channel": 2)", field)),
                        PackageErrorCode::invalid_value, "/parameters/1/send/channel");
        }
    }
}

TEST_CASE("device package enforces parameter domains", "[device][package]") {
    SECTION("integer bounds and step") {
        REQUIRE(parse_package(replace_in_document(R"("min": 0)", R"("min": 127)")));
        check_error(parse_package(replace_in_document(R"("min": 0)", R"("min": 128)")),
                    PackageErrorCode::invalid_value, "/parameters/0/domain");
        for (const auto field : {R"("step": 0)", R"("step": -1)"}) {
            CAPTURE(field);
            check_error(parse_package(replace_in_document(R"("step": 1)", field)),
                        PackageErrorCode::invalid_value, "/parameters/0/domain");
        }
    }
    SECTION("integer domain fits the mapping value range") {
        constexpr std::string_view domain_and_mapping =
            R"("min": 0, "max": 127, "step": 1}, "send": {"kind": "cc7", "number": 74)";
        for (const auto kind : {"cc7", "cc14", "rpn", "nrpn"}) {
            const auto maximum = std::string_view(kind) == "cc7" ? 127 : 16383;
            const auto document = [&](int minimum, int max) {
                return replace_in_document(
                    domain_and_mapping,
                    R"("min": )" + std::to_string(minimum) + R"(, "max": )" + std::to_string(max) +
                        R"(, "step": 1}, "send": {"kind": ")" + kind + R"(", "number": 0)");
            };
            CAPTURE(kind);
            REQUIRE(parse_package(document(0, maximum)));
            check_error(parse_package(document(0, maximum + 1)), PackageErrorCode::invalid_value,
                        "/parameters/0/domain");
            check_error(parse_package(document(-1, maximum)), PackageErrorCode::invalid_value,
                        "/parameters/0/domain");
        }
    }
    SECTION("enum values must be non-empty and distinct") {
        for (const auto replacement : {R"(["poly", ""])", R"(["poly", "poly"])"}) {
            CAPTURE(replacement);
            check_error(parse_package(replace_in_document(R"(["poly", "mono"])", replacement)),
                        PackageErrorCode::invalid_value, "/parameters/1/domain/values/1");
        }
        check_error(parse_package(replace_in_document(R"(["poly", "mono"])", "[]")),
                    PackageErrorCode::budget_exceeded, "/parameters/1/domain/values");
    }
}

TEST_CASE("device package enforces count budgets", "[device][package]") {
    REQUIRE(parse_package(valid, {.max_parameters = 2, .max_operations = 2, .max_enum_values = 2}));

    check_error(parse_package(valid, {.max_parameters = 1}), PackageErrorCode::budget_exceeded,
                "/parameters");
    check_error(parse_package(valid, {.max_operations = 1}), PackageErrorCode::budget_exceeded,
                "/operations");
    check_error(parse_package(valid, {.max_enum_values = 1}), PackageErrorCode::budget_exceeded,
                "/parameters/1/domain/values");
}

TEST_CASE("device package enforces operation effects and positive budgets", "[device][package]") {
    check_error(
        parse_package(replace_in_document(R"("effect": "volatile")", R"("effect": "persistent")")),
        PackageErrorCode::invalid_value, "/operations/0/effect");
    check_error(parse_package(replace_in_document(R"("maxFrames": 1)", R"("maxFrames": 0)")),
                PackageErrorCode::invalid_value, "/operations/0");
    check_error(parse_package(replace_in_document(R"("maxBytes": 3)", R"("maxBytes": 0)")),
                PackageErrorCode::invalid_value, "/operations/0");
}

TEST_CASE("device package rejects oversize documents", "[device][package]") {
    REQUIRE(parse_package(valid, {.max_document_bytes = valid.size()}));
    check_error(parse_package(valid, {.max_document_bytes = valid.size() - 1}),
                PackageErrorCode::document_too_large, "/");
}

TEST_CASE("device package loader enforces relative paths and file budgets", "[device][package]") {
    const PackageFileFixture fixture;
    const auto absolute = fs::absolute(fixture.file);
    REQUIRE(fs::is_regular_file(absolute));

    SECTION("relative paths and size limits") {
        const auto loaded = load_package(fixture.file, {.max_document_bytes = valid.size()});
        REQUIRE(loaded);
        CHECK(loaded.value().id == "org.pulp.fixture.panel1");

        const auto oversized = load_package(fixture.file, {.max_document_bytes = valid.size() - 1});
        check_error(oversized, PackageErrorCode::document_too_large, "/");
        CHECK(oversized.error().message == "package file exceeds byte budget");
    }
    SECTION("absolute and traversal paths") {
        REQUIRE(fs::create_directory(fixture.directory / "nested"));
        const auto traversal = fixture.directory / "nested" / ".." / fixture.file.filename();
        REQUIRE(fs::equivalent(traversal, fixture.file));

        check_error(load_package(absolute), PackageErrorCode::unsafe_path, "/");
        check_error(load_package(fs::path("..") / "package.json"), PackageErrorCode::unsafe_path,
                    "/");
        check_error(load_package(traversal), PackageErrorCode::unsafe_path, "/");
    }
    SECTION("dots within a filename") {
        const auto dotted = fixture.directory / "panel..json";
        fs::rename(fixture.file, dotted);
        REQUIRE(load_package(dotted));
    }
    SECTION("missing file and directory") {
        check_error(load_package(fixture.directory / "missing.json"),
                    PackageErrorCode::file_unreadable, "/");
        check_error(load_package(fixture.directory), PackageErrorCode::file_unreadable, "/");
    }
#if !defined(_WIN32)
    SECTION("unreadable regular file") {
        fs::permissions(fixture.file, fs::perms::none);
        REQUIRE(fs::is_regular_file(fixture.file));
        if (std::ifstream(fixture.file))
            SKIP("The test process can read the fixture despite its permissions");
        check_error(load_package(fixture.file), PackageErrorCode::file_unreadable, "/");
        check_error(load_package(fixture.file, {.max_document_bytes = valid.size() - 1}),
                    PackageErrorCode::document_too_large, "/");
    }
#endif
}

TEST_CASE("device package loader rejects symlinks in file paths", "[device][package]") {
    const PackageFileFixture fixture;
    const auto link = fixture.directory / "link";
    std::error_code ec;

    SECTION("file symlink") {
        fs::create_symlink(fixture.file.filename(), link, ec);
        if (ec)
            SKIP("Symlink creation unavailable: " << ec.message());
        REQUIRE(fs::equivalent(link, fixture.file));
        check_error(load_package(link), PackageErrorCode::unsafe_path, "/");
    }
    SECTION("directory symlink") {
        fs::create_directory_symlink(fs::absolute(fixture.directory), link, ec);
        if (ec)
            SKIP("Symlink creation unavailable: " << ec.message());
        REQUIRE(fs::equivalent(link / fixture.file.filename(), fixture.file));
        check_error(load_package(link / fixture.file.filename()), PackageErrorCode::unsafe_path,
                    "/");
    }
}
