// Helpers shared by the GPU health translation units. Internal to
// tools/cli/gpu_health; not installed.
#pragma once

#include <pulp_tooling/gpu_health/health_result.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace pulp::tooling::gpu_health::detail {

inline EvidenceEvent event(Stage stage, Verdict verdict, std::string code, std::string detail) {
    if (detail.size() > 1024) {
        detail.resize(1021);
        detail += "...";
    }
    return EvidenceEvent{0, stage, verdict, std::move(code), std::move(detail)};
}

inline std::optional<std::string> bounded_identity(std::string_view value) {
    if (value.empty())
        return std::nullopt;
    constexpr std::size_t limit = 256;
    return std::string(value.substr(0, limit));
}

} // namespace pulp::tooling::gpu_health::detail
