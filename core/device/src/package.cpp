#include <pulp/device/package.hpp>

#include <choc/text/choc_JSON.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <limits>
#include <set>
#include <string>
#include <string_view>

namespace pulp::device {
namespace {
using choc::value::ValueView;

enum class JsonPreScan { ok, invalid_encoding, nesting_exceeded };

// CHOC recursively parses each container, so cap the depth before calling it.
JsonPreScan pre_scan_json(std::string_view json) {
    constexpr std::size_t max_depth = 32;
    std::size_t depth = 0;
    bool in_string = false;
    bool escaped = false;
    unsigned char previous = 0;
    for (unsigned char c : json) {
        // CHOC accepts overlong UTF-8, which can conceal ASCII delimiters from a byte scan.
        if (c == 0 || c == 0xc0 || c == 0xc1 || (previous == 0xe0 && c < 0xa0) ||
            (previous == 0xf0 && c < 0x90))
            return JsonPreScan::invalid_encoding;
        previous = c;

        if (in_string) {
            if (escaped)
                escaped = false;
            else if (c == '\\')
                escaped = true;
            else if (c == '"')
                in_string = false;
        } else if (c == '"') {
            in_string = true;
        } else if (c == '{' || c == '[') {
            if (++depth > max_depth)
                return JsonPreScan::nesting_exceeded;
        } else if ((c == '}' || c == ']') && depth > 0) {
            --depth;
        }
    }
    return JsonPreScan::ok;
}

runtime::Result<DevicePackage, PackageError> fail(PackageErrorCode code, std::string path,
                                                  std::string message) {
    return runtime::Result<DevicePackage, PackageError>(
        runtime::Err(PackageError{code, std::move(path), std::move(message)}));
}

PackageError error(PackageErrorCode code, std::string path, std::string message) {
    return {code, std::move(path), std::move(message)};
}

bool safe_id(std::string_view value) {
    if (value.empty())
        return false;
    for (unsigned char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '.' || c == '_' || c == '-')
            continue;
        return false;
    }
    return true;
}

bool has_only(ValueView object, std::initializer_list<std::string_view> allowed,
              std::string& unknown) {
    for (uint32_t i = 0; i < object.size(); ++i) {
        const auto name = object.getObjectMemberAt(i).name;
        if (std::find(allowed.begin(), allowed.end(), name) == allowed.end()) {
            unknown = std::string(name);
            return false;
        }
    }
    return true;
}

bool required_string(ValueView object, std::string_view name, std::string& out, PackageError& issue,
                     std::string_view path) {
    auto value = object[name];
    if (!value.isString() || value.getString().empty()) {
        issue =
            error(value.isVoid() ? PackageErrorCode::missing_field : PackageErrorCode::wrong_type,
                  std::string(path) + "/" + std::string(name), "expected non-empty string");
        return false;
    }
    out = std::string(value.getString());
    return true;
}

bool optional_string(ValueView object, std::string_view name, std::string& out, PackageError& issue,
                     std::string_view path) {
    auto value = object[name];
    if (value.isVoid())
        return true;
    if (!value.isString() || value.getString().empty()) {
        issue = error(PackageErrorCode::wrong_type, std::string(path) + "/" + std::string(name),
                      "expected non-empty string");
        return false;
    }
    out = std::string(value.getString());
    return true;
}

bool required_int(ValueView object, std::string_view name, std::int64_t& out, PackageError& issue,
                  std::string_view path) {
    auto value = object[name];
    if (!value.isInt()) {
        issue =
            error(value.isVoid() ? PackageErrorCode::missing_field : PackageErrorCode::wrong_type,
                  std::string(path) + "/" + std::string(name), "expected integer");
        return false;
    }
    out = value.getInt64();
    return true;
}

bool required_uint(ValueView object, std::string_view name, std::uint32_t& out, PackageError& issue,
                   std::string_view path) {
    std::int64_t value = 0;
    if (!required_int(object, name, value, issue, path))
        return false;
    if (value < 0 || value > std::numeric_limits<std::uint32_t>::max()) {
        issue = error(PackageErrorCode::invalid_value, std::string(path) + "/" + std::string(name),
                      "integer is outside the unsigned 32-bit range");
        return false;
    }
    out = static_cast<std::uint32_t>(value);
    return true;
}

bool parse_mapping(ValueView object, ParameterMapping& mapping, PackageError& issue,
                   std::string_view path) {
    std::string unknown;
    if (!object.isObject() || !has_only(object, {"kind", "number", "channel"}, unknown)) {
        issue = error(PackageErrorCode::unknown_field, std::string(path),
                      "unknown mapping field " + unknown);
        return false;
    }
    std::string kind;
    if (!required_string(object, "kind", kind, issue, path))
        return false;
    if (kind == "cc7")
        mapping.kind = MappingKind::cc7;
    else if (kind == "cc14")
        mapping.kind = MappingKind::cc14;
    else if (kind == "rpn")
        mapping.kind = MappingKind::rpn;
    else if (kind == "nrpn")
        mapping.kind = MappingKind::nrpn;
    else {
        issue = error(PackageErrorCode::invalid_value, std::string(path) + "/kind",
                      "unsupported mapping kind");
        return false;
    }
    std::int64_t number = 0;
    if (!required_int(object, "number", number, issue, path))
        return false;
    const auto max_number = (mapping.kind == MappingKind::cc7)    ? 127
                            : (mapping.kind == MappingKind::cc14) ? 31
                                                                  : 16383;
    if (number < 0 || number > max_number) {
        issue = error(PackageErrorCode::invalid_value, std::string(path) + "/number",
                      "mapping number is outside its wire range");
        return false;
    }
    mapping.number = static_cast<std::uint16_t>(number);
    auto channel = object["channel"];
    if (!channel.isVoid()) {
        if (!channel.isInt() || channel.getInt64() < 1 || channel.getInt64() > 16) {
            issue = error(PackageErrorCode::invalid_value, std::string(path) + "/channel",
                          "channel must be 1..16");
            return false;
        }
        mapping.channel = static_cast<std::uint8_t>(channel.getInt64());
    }
    return true;
}

bool parse_parameter(ValueView object, ParameterDescriptor& parameter, PackageError& issue,
                     std::size_t index, const DevicePackageLimits& limits) {
    const auto path = "/parameters/" + std::to_string(index);
    std::string unknown;
    if (!object.isObject() || !has_only(object, {"id", "unit", "domain", "send"}, unknown)) {
        issue = error(PackageErrorCode::unknown_field, path, "unknown parameter field " + unknown);
        return false;
    }
    if (!required_string(object, "id", parameter.id, issue, path) || !safe_id(parameter.id)) {
        if (issue.path.empty())
            issue = error(PackageErrorCode::invalid_value, path + "/id",
                          "id contains unsafe characters");
        return false;
    }
    if (!optional_string(object, "unit", parameter.unit, issue, path))
        return false;
    auto domain = object["domain"];
    if (!domain.isObject()) {
        issue =
            error(domain.isVoid() ? PackageErrorCode::missing_field : PackageErrorCode::wrong_type,
                  path + "/domain", "expected object");
        return false;
    }
    if (!has_only(domain, {"kind", "min", "max", "step", "values"}, unknown)) {
        issue = error(PackageErrorCode::unknown_field, path + "/domain",
                      "unknown domain field " + unknown);
        return false;
    }
    std::string domain_kind;
    if (!required_string(domain, "kind", domain_kind, issue, path + "/domain"))
        return false;
    if (domain_kind == "integer") {
        parameter.domain.kind = DomainKind::integer;
        if (!required_int(domain, "min", parameter.domain.minimum, issue, path + "/domain") ||
            !required_int(domain, "max", parameter.domain.maximum, issue, path + "/domain") ||
            !required_int(domain, "step", parameter.domain.step, issue, path + "/domain"))
            return false;
        if (parameter.domain.minimum > parameter.domain.maximum || parameter.domain.step <= 0) {
            issue =
                error(PackageErrorCode::invalid_value, path + "/domain", "invalid integer domain");
            return false;
        }
        if (!domain["values"].isVoid()) {
            issue = error(PackageErrorCode::invalid_value, path + "/domain/values",
                          "integer domains cannot declare enum values");
            return false;
        }
    } else if (domain_kind == "enum") {
        parameter.domain.kind = DomainKind::enumeration;
        auto values = domain["values"];
        if (!values.isArray() || values.size() == 0 || values.size() > limits.max_enum_values) {
            issue = error(values.isVoid() ? PackageErrorCode::missing_field
                                          : PackageErrorCode::budget_exceeded,
                          path + "/domain/values", "enum values must be a bounded non-empty array");
            return false;
        }
        std::set<std::string> seen;
        for (uint32_t i = 0; i < values.size(); ++i) {
            if (!values[i].isString() || values[i].getString().empty() ||
                !seen.insert(std::string(values[i].getString())).second) {
                issue = error(PackageErrorCode::invalid_value,
                              path + "/domain/values/" + std::to_string(i),
                              "enum values must be unique non-empty strings");
                return false;
            }
            parameter.domain.enum_values.emplace_back(values[i].getString());
        }
    } else {
        issue = error(PackageErrorCode::invalid_value, path + "/domain/kind",
                      "kind must be integer or enum");
        return false;
    }
    if (!parse_mapping(object["send"], parameter.send, issue, path + "/send"))
        return false;
    const auto max_value = parameter.send.kind == MappingKind::cc7 ? 127 : 16383;
    if (parameter.domain.kind == DomainKind::integer &&
        (parameter.domain.minimum < 0 || parameter.domain.maximum > max_value)) {
        issue = error(PackageErrorCode::invalid_value, path + "/domain",
                      "integer domain is outside the mapping value range");
        return false;
    }
    return true;
}

bool parse_operation(ValueView object, OperationDescriptor& operation, PackageError& issue,
                     std::size_t index) {
    const auto path = "/operations/" + std::to_string(index);
    std::string unknown;
    if (!object.isObject() ||
        !has_only(object, {"id", "effect", "maxFrames", "maxBytes", "deadlineMs", "minimumGapMs"},
                  unknown)) {
        issue = error(PackageErrorCode::unknown_field, path, "unknown operation field " + unknown);
        return false;
    }
    if (!required_string(object, "id", operation.id, issue, path) || !safe_id(operation.id)) {
        if (issue.path.empty())
            issue = error(PackageErrorCode::invalid_value, path + "/id",
                          "id contains unsafe characters");
        return false;
    }
    if (!required_string(object, "effect", operation.effect, issue, path))
        return false;
    if (operation.effect != "read-only" && operation.effect != "volatile") {
        issue = error(PackageErrorCode::invalid_value, path + "/effect",
                      "effect must be read-only or volatile");
        return false;
    }
    if (!required_uint(object, "maxFrames", operation.max_frames, issue, path) ||
        !required_uint(object, "maxBytes", operation.max_bytes, issue, path) ||
        !required_uint(object, "deadlineMs", operation.deadline_ms, issue, path) ||
        !required_uint(object, "minimumGapMs", operation.minimum_gap_ms, issue, path))
        return false;
    if (operation.max_frames == 0 || operation.max_bytes == 0) {
        issue = error(PackageErrorCode::invalid_value, path, "operation budgets must be positive");
        return false;
    }
    return true;
}
} // namespace

runtime::Result<DevicePackage, PackageError> parse_package(std::string_view json,
                                                           const DevicePackageLimits& limits) {
    if (json.size() > limits.max_document_bytes)
        return fail(PackageErrorCode::document_too_large, "/", "document exceeds parse budget");
    const auto pre_scan = pre_scan_json(json);
    if (pre_scan == JsonPreScan::nesting_exceeded)
        return fail(PackageErrorCode::budget_exceeded, "/", "JSON nesting exceeds parse budget");
    if (pre_scan == JsonPreScan::invalid_encoding)
        return fail(PackageErrorCode::invalid_json, "/", "JSON contains invalid encoding");
    try {
        // CHOC reads to a NUL terminator, even when called with a string_view.
        auto root = choc::json::parse(std::string(json));
        if (!root.isObject())
            return fail(PackageErrorCode::wrong_type, "/", "package must be a JSON object");
        std::string unknown;
        if (!has_only(root,
                      {"schemaVersion", "revision", "id", "packageVersion", "minSdk", "model",
                       "identity", "parameters", "operations", "source"},
                      unknown))
            return fail(PackageErrorCode::unknown_field, "/" + unknown, "unknown package field");
        DevicePackage package;
        PackageError issue{};
        std::int64_t schema = 0;
        if (!required_int(root, "schemaVersion", schema, issue, ""))
            return fail(issue.code, issue.path, issue.message);
        if (schema != 1)
            return fail(PackageErrorCode::invalid_value, "/schemaVersion",
                        "schemaVersion must be 1");
        package.schema_version = 1;
        if (!required_string(root, "revision", package.revision, issue, ""))
            return fail(issue.code, issue.path, issue.message);
        if (!safe_id(package.revision))
            return fail(PackageErrorCode::invalid_value, "/revision",
                        "revision must be a safe identifier");
        if (!required_string(root, "id", package.id, issue, ""))
            return fail(issue.code, issue.path, issue.message);
        if (!safe_id(package.id))
            return fail(PackageErrorCode::invalid_value, "/id", "id must be a safe identifier");
        if (!required_string(root, "packageVersion", package.package_version, issue, "") ||
            !required_string(root, "minSdk", package.minimum_sdk, issue, ""))
            return fail(issue.code, issue.path, issue.message);
        auto model = root["model"];
        if (!model.isObject() || !has_only(model, {"manufacturer", "name"}, unknown))
            return fail(model.isVoid() ? PackageErrorCode::missing_field
                                       : PackageErrorCode::unknown_field,
                        "/model", "model must contain only manufacturer and name");
        if (!required_string(model, "manufacturer", package.model.manufacturer, issue, "/model") ||
            !required_string(model, "name", package.model.name, issue, "/model"))
            return fail(issue.code, issue.path, issue.message);
        auto identity = root["identity"];
        if (!identity.isObject() || !has_only(identity, {"mode", "evidence"}, unknown))
            return fail(identity.isVoid() ? PackageErrorCode::missing_field
                                          : PackageErrorCode::unknown_field,
                        "/identity", "identity must contain only mode and evidence");
        if (!required_string(identity, "mode", package.identity_mode, issue, "/identity") ||
            !required_string(identity, "evidence", package.identity_evidence, issue, "/identity"))
            return fail(issue.code, issue.path, issue.message);
        auto parameters = root["parameters"];
        if (!parameters.isArray())
            return fail(parameters.isVoid() ? PackageErrorCode::missing_field
                                            : PackageErrorCode::wrong_type,
                        "/parameters", "expected array");
        if (parameters.size() > limits.max_parameters)
            return fail(PackageErrorCode::budget_exceeded, "/parameters",
                        "parameter count exceeds budget");
        std::set<std::string> parameter_ids;
        for (uint32_t i = 0; i < parameters.size(); ++i) {
            ParameterDescriptor descriptor;
            if (!parse_parameter(parameters[i], descriptor, issue, i, limits))
                return fail(issue.code, issue.path, issue.message);
            if (!parameter_ids.insert(descriptor.id).second)
                return fail(PackageErrorCode::duplicate_id,
                            "/parameters/" + std::to_string(i) + "/id", "duplicate parameter id");
            package.parameters.push_back(std::move(descriptor));
        }
        auto operations = root["operations"];
        if (!operations.isArray())
            return fail(operations.isVoid() ? PackageErrorCode::missing_field
                                            : PackageErrorCode::wrong_type,
                        "/operations", "expected array");
        if (operations.size() > limits.max_operations)
            return fail(PackageErrorCode::budget_exceeded, "/operations",
                        "operation count exceeds budget");
        std::set<std::string> operation_ids;
        for (uint32_t i = 0; i < operations.size(); ++i) {
            OperationDescriptor descriptor;
            if (!parse_operation(operations[i], descriptor, issue, i))
                return fail(issue.code, issue.path, issue.message);
            if (!operation_ids.insert(descriptor.id).second)
                return fail(PackageErrorCode::duplicate_id,
                            "/operations/" + std::to_string(i) + "/id", "duplicate operation id");
            package.operations.push_back(std::move(descriptor));
        }
        auto source = root["source"];
        if (!source.isObject() ||
            !has_only(source, {"kind", "origin", "license", "importerVersion"}, unknown))
            return fail(source.isVoid() ? PackageErrorCode::missing_field
                                        : PackageErrorCode::unknown_field,
                        "/source", "source must contain only provenance fields");
        if (!required_string(source, "kind", package.source.kind, issue, "/source") ||
            !required_string(source, "origin", package.source.origin, issue, "/source") ||
            !required_string(source, "license", package.source.license, issue, "/source") ||
            !required_string(source, "importerVersion", package.source.importer_version, issue,
                             "/source"))
            return fail(issue.code, issue.path, issue.message);
        return runtime::Result<DevicePackage, PackageError>(runtime::Ok(std::move(package)));
    } catch (const choc::json::ParseError&) {
        return fail(PackageErrorCode::invalid_json, "/", "malformed JSON");
    } catch (...) {
        return fail(PackageErrorCode::invalid_json, "/", "JSON parser failure");
    }
}

runtime::Result<DevicePackage, PackageError> load_package(const std::filesystem::path& path,
                                                          const DevicePackageLimits& limits) {
    namespace fs = std::filesystem;
    if (path.empty() || path.has_root_path() ||
        std::find(path.begin(), path.end(), "..") != path.end())
        return fail(PackageErrorCode::unsafe_path, "/", "absolute and traversal paths are refused");

    fs::path prefix;
    std::error_code ec;
    for (const auto& component : path) {
        prefix /= component;
        const auto status = fs::symlink_status(prefix, ec);
        if (ec)
            return fail(PackageErrorCode::file_unreadable, "/", "package path is inaccessible");
        if (fs::is_symlink(status))
            return fail(PackageErrorCode::unsafe_path, "/",
                        "symlinks in package paths are refused");
    }
    if (!fs::is_regular_file(path, ec))
        return fail(PackageErrorCode::file_unreadable, "/", "package path is not a regular file");
    const auto size = fs::file_size(path, ec);
    if (ec)
        return fail(PackageErrorCode::file_unreadable, "/", "package file size is unavailable");
    if (size > limits.max_document_bytes)
        return fail(PackageErrorCode::document_too_large, "/", "package file exceeds byte budget");
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
        return fail(PackageErrorCode::file_unreadable, "/", "package file cannot be opened");

    std::string text;
    text.reserve(static_cast<std::size_t>(size));
    std::array<char, 4096> buffer;
    while (stream) {
        stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = static_cast<std::size_t>(stream.gcount());
        if (count > limits.max_document_bytes - text.size())
            return fail(PackageErrorCode::document_too_large, "/",
                        "package file exceeds byte budget");
        text.append(buffer.data(), count);
    }
    if (stream.bad() || !stream.eof())
        return fail(PackageErrorCode::file_unreadable, "/", "package file cannot be read");
    return parse_package(text, limits);
}

const char* to_string(MappingKind kind) noexcept {
    switch (kind) {
    case MappingKind::cc7:
        return "cc7";
    case MappingKind::cc14:
        return "cc14";
    case MappingKind::rpn:
        return "rpn";
    case MappingKind::nrpn:
        return "nrpn";
    }
    return "unknown";
}
const char* to_string(DomainKind kind) noexcept {
    return kind == DomainKind::integer ? "integer" : "enum";
}
const char* to_string(PackageErrorCode code) noexcept {
    switch (code) {
    case PackageErrorCode::invalid_json:
        return "invalid-json";
    case PackageErrorCode::document_too_large:
        return "document-too-large";
    case PackageErrorCode::wrong_type:
        return "wrong-type";
    case PackageErrorCode::missing_field:
        return "missing-field";
    case PackageErrorCode::unknown_field:
        return "unknown-field";
    case PackageErrorCode::invalid_value:
        return "invalid-value";
    case PackageErrorCode::duplicate_id:
        return "duplicate-id";
    case PackageErrorCode::budget_exceeded:
        return "budget-exceeded";
    case PackageErrorCode::unsafe_path:
        return "unsafe-path";
    case PackageErrorCode::file_unreadable:
        return "file-unreadable";
    }
    return "unknown";
}
} // namespace pulp::device
