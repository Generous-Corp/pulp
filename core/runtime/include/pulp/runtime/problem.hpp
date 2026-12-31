#pragma once

/// @file problem.hpp
/// Structured, actionable failures shared by CLI, MCP, and runtime jobs.

#include <string>
#include <string_view>
#include <optional>

namespace pulp::runtime {

/// A failure that tells the caller what happened and what to do next.
///
/// `code` is a stable identifier from `docs/status/problem-codes.yaml`.
/// `sentence` is safe for a human-facing diagnostic. `retryable` describes
/// whether retrying the same request can be useful. `next_action` is mandatory
/// and must give a concrete recovery step.
struct Problem {
    std::string code;
    std::string sentence;
    bool retryable = false;
    std::string next_action;

    [[nodiscard]] bool valid() const noexcept {
        return !code.empty() && !sentence.empty() && !next_action.empty();
    }
};

/// Lightweight view of a registered problem code for non-owning callers.
struct ProblemCode {
    std::string_view code;
    std::string_view sentence;
    bool retryable = false;
    std::string_view next_action;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return !code.empty() && !sentence.empty() && !next_action.empty();
    }
};

/// Return true only when `code` is present in the canonical problem registry.
/// The implementation is supplied by the runtime library so CLI and MCP use
/// the same registry.
[[nodiscard]] bool is_registered_problem_code(std::string_view code) noexcept;

/// Look up one registered code. An unknown code returns an empty optional so a
/// caller cannot accidentally emit an unregistered diagnostic.
[[nodiscard]] std::optional<ProblemCode> lookup_problem_code(std::string_view code) noexcept;

}  // namespace pulp::runtime
