// Helpers shared by the GPU probe recipe translation units: result and pass
// construction, artifact binding, digests and test-fault hooks. Internal to
// tools/cli/gpu_probe; not installed.
#pragma once

#include <pulp_tooling/gpu_probe/recipes.hpp>

#include <pulp/runtime/crypto.hpp>

#include <bit>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace pulp::tooling::gpu_probe::detail {

inline std::string digest(std::span<const std::uint8_t> bytes) {
    return runtime::sha256_hex(bytes.data(), bytes.size());
}

inline std::string digest(std::string_view text) {
    return runtime::sha256_hex(text);
}

inline std::string evidence_id(const RunOptions& options, std::string_view fallback) {
    if (options.gpu_evidence_id)
        return *options.gpu_evidence_id;
    if (auto bytes = runtime::secure_random_bytes(16); bytes && bytes->size() == 16)
        return runtime::hex_encode(*bytes);
    (void)fallback;
    throw std::runtime_error("GPU probe could not allocate a unique evidence identifier");
}

inline std::optional<std::string> bounded(std::string_view value) {
    if (value.empty())
        return std::nullopt;
    return std::string(value.substr(0, 256));
}

inline AdapterClass adapter_class(std::string_view value) {
    if (value == "discrete-gpu" || value == "integrated-gpu")
        return AdapterClass::hardware;
    if (value == "cpu")
        return AdapterClass::software;
    return AdapterClass::unknown;
}

inline ProbeResult base_result(const RecipeDefinition& recipe, const RunOptions& options,
                               std::string_view source, bool source_is_digest = false) {
    ProbeResult result;
    result.recipe_id = std::string(recipe.id);
    result.source_digest = source_is_digest ? std::string(source) : digest(source);
    std::ostringstream signature;
    signature << recipe.id << '\n'
              << recipe.source_identity << '\n'
              << result.source_digest << '\n'
              << recipe.dimensions.width << 'x' << recipe.dimensions.height << ':'
              << recipe.dimensions.work_items << '\n'
              << recipe.seed << '\n'
              << recipe.clock << '\n'
              << recipe.input_format << '\n'
              << recipe.output_format << '\n'
              << recipe.encoding << '\n'
              << recipe.tolerance.absolute << ':' << recipe.tolerance.relative << '\n'
              << static_cast<int>(recipe.adapter_policy) << '\n'
              << recipe.bounds.max_numeric_samples << ':' << recipe.bounds.max_artifacts << ':'
              << recipe.bounds.max_artifact_bytes << ':' << recipe.bounds.max_total_artifact_bytes
              << '\n'
              << (options.apply_negative_mutation ? recipe.negative_mutation
                                                  : recipe.positive_control);
    result.signature_digest = digest(signature.str());
    result.gpu_evidence_id = evidence_id(options, result.signature_digest);
    result.dimensions = recipe.dimensions;
    result.seed = recipe.seed;
    result.clock = std::string(recipe.clock);
    result.input_format = std::string(recipe.input_format);
    result.output_format = std::string(recipe.output_format);
    result.encoding = std::string(recipe.encoding);
    result.tolerance = recipe.tolerance;
    result.adapter_policy = recipe.adapter_policy;
    if (options.apply_negative_mutation)
        result.mutation = std::string(recipe.negative_mutation);
    return result;
}

inline PassResult pass(std::uint32_t sequence, std::string_view name, Verdict verdict,
                       bool work_completed, std::string code) {
    PassResult out;
    out.sequence = sequence;
    out.name = std::string(name);
    out.verdict = verdict;
    out.work_completed = work_completed;
    out.code = std::move(code);
    return out;
}

inline ArtifactPayload artifact(std::string name, ArtifactKind kind, std::string mime,
                                std::vector<std::uint8_t> bytes) {
    ArtifactPayload out;
    out.artifact.name = std::move(name);
    out.artifact.kind = kind;
    out.artifact.mime = std::move(mime);
    out.artifact.bytes = bytes.size();
    out.artifact.sha256 = digest(bytes);
    out.bytes = std::move(bytes);
    return out;
}

inline void attach(RecipeRun& run, ArtifactPayload payload) {
    run.result.artifacts.push_back(payload.artifact);
    run.payloads.push_back(std::move(payload));
}

inline void unavailable_passes(ProbeResult& result, const RecipeDefinition& recipe,
                               std::string code) {
    result.verdict = Verdict::unavailable;
    for (std::uint32_t i = 0; i < recipe.semantic_passes.size(); ++i)
        result.passes.push_back(
            pass(i, recipe.semantic_passes[i], Verdict::unavailable, false, code));
}

inline void unverified_passes(ProbeResult& result, const RecipeDefinition& recipe,
                              std::string code) {
    result.verdict = Verdict::unverified;
    for (std::uint32_t i = 0; i < recipe.semantic_passes.size(); ++i)
        result.passes.push_back(
            pass(i, recipe.semantic_passes[i], Verdict::unverified, false, code));
}

inline bool native_recipe_test_fault(std::string_view name) {
#if PULP_GPU_PROBE_NATIVE_TEST_FAULTS
    const auto* fault = std::getenv("PULP_GPU_PROBE_NATIVE_TEST_FAULT");
    return fault != nullptr && name == fault;
#else
    (void)name;
    return false;
#endif
}

// CI's software-renderer lanes set this explicitly so a hosted runner cannot
// accidentally select a native adapter and report hardware coverage. Dawn's
// fallback adapter is WARP on Windows and the software Vulkan adapter (usually
// lavapipe) on Linux. An unset variable preserves the normal high-performance
// selection used by developers and hardware lanes.
inline bool software_adapter_requested() {
    const auto* value = std::getenv("PULP_GPU_SOFTWARE_ADAPTER");
    if (value == nullptr)
        return false;
    const std::string_view text(value);
    return text == "1" || text == "true" || text == "TRUE" || text == "on" || text == "ON";
}

inline std::vector<std::uint8_t> floats_as_bytes(std::span<const float> values) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(values.size_bytes());
    for (const float value : values) {
        const auto bits = std::bit_cast<std::uint32_t>(value);
        bytes.push_back(static_cast<std::uint8_t>(bits));
        bytes.push_back(static_cast<std::uint8_t>(bits >> 8u));
        bytes.push_back(static_cast<std::uint8_t>(bits >> 16u));
        bytes.push_back(static_cast<std::uint8_t>(bits >> 24u));
    }
    return bytes;
}

inline bool replace_once(std::string& value, std::string_view from, std::string_view to) {
    const auto at = value.find(from);
    if (at == std::string::npos || value.find(from, at + from.size()) != std::string::npos)
        return false;
    value.replace(at, from.size(), to);
    return true;
}

inline bool validation_fail(std::string* error, std::string message) {
    if (error)
        *error = std::move(message);
    return false;
}

} // namespace pulp::tooling::gpu_probe::detail
