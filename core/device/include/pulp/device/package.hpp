#pragma once

#include <pulp/runtime/result.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace pulp::device {

enum class MappingKind { cc7, cc14, rpn, nrpn };

enum class DomainKind { integer, enumeration };

struct DevicePackageLimits {
    std::size_t max_document_bytes = 64 * 1024;
    std::size_t max_parameters = 256;
    std::size_t max_operations = 64;
    std::size_t max_enum_values = 128;
};

struct ParameterDomain {
    DomainKind kind = DomainKind::integer;
    std::int64_t minimum = 0;
    std::int64_t maximum = 0;
    std::int64_t step = 1;
    std::vector<std::string> enum_values;
};

struct ParameterMapping {
    MappingKind kind = MappingKind::cc7;
    std::uint16_t number = 0;
    std::uint8_t channel = 0; // zero means the selected binding channel
};

struct ParameterDescriptor {
    std::string id;
    std::string unit;
    ParameterDomain domain;
    ParameterMapping send;
};

struct OperationDescriptor {
    std::string id;
    std::string effect;
    std::uint32_t max_frames = 0;
    std::uint32_t max_bytes = 0;
    std::uint32_t deadline_ms = 0;
    std::uint32_t minimum_gap_ms = 0;
};

struct ModelIdentity {
    std::string manufacturer;
    std::string name;
};

struct Provenance {
    std::string kind;
    std::string origin;
    std::string license;
    std::string importer_version;
};

struct DevicePackage {
    std::uint32_t schema_version = 0;
    std::string revision;
    std::string id;
    std::string package_version;
    std::string minimum_sdk;
    ModelIdentity model;
    std::string identity_mode;
    std::string identity_evidence;
    std::vector<ParameterDescriptor> parameters;
    std::vector<OperationDescriptor> operations;
    Provenance source;
};

enum class PackageErrorCode {
    invalid_json,
    document_too_large,
    wrong_type,
    missing_field,
    unknown_field,
    invalid_value,
    duplicate_id,
    budget_exceeded,
    unsafe_path,
    file_unreadable,
};

struct PackageError {
    PackageErrorCode code;
    std::string path;
    std::string message;
};

runtime::Result<DevicePackage, PackageError> parse_package(std::string_view json,
                                                           const DevicePackageLimits& limits = {});

runtime::Result<DevicePackage, PackageError> load_package(const std::filesystem::path& path,
                                                          const DevicePackageLimits& limits = {});

const char* to_string(MappingKind kind) noexcept;
const char* to_string(DomainKind kind) noexcept;
const char* to_string(PackageErrorCode code) noexcept;

} // namespace pulp::device
