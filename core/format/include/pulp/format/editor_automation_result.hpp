#pragma once

/// @file editor_automation_result.hpp
/// The status and result of one editor automation request
/// (editor_automation_requests.hpp). Kept apart from the editor-host headers
/// so an editor's automation code can build a result without them.

#include <cstdint>
#include <string>
#include <utility>

namespace pulp::format {

/// Outcome of one automation request. The values are the
/// `PULP_EDITOR_AUTOMATION_*` status codes of clap_editor_automation.h, which
/// clap_editor_automation.hpp checks.
enum class AutomationStatus : std::int32_t {
    ok = 0,
    invalid_argument = 1,
    wrong_thread = 2,
    no_editor = 3,
    unsupported = 4,
    bad_request = 5,
    unknown_request = 6,
    missed = 7,
    refused = 8,
    internal_error = 9,
};

/// A request's status, its JSON reply when `ok`, and the reason otherwise.
struct AutomationResult {
    AutomationStatus status = AutomationStatus::unsupported;
    std::string reply_json;
    std::string error;

    static AutomationResult success(std::string reply) {
        return {AutomationStatus::ok, std::move(reply), {}};
    }
    static AutomationResult failure(AutomationStatus status, std::string why) {
        return {status, {}, std::move(why)};
    }
};

} // namespace pulp::format
