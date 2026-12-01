#pragma once

/// @file editor_automation_requests.hpp
/// The status-reporting form of an editor's observation and input automation.
///
/// `EditorAutomation::observe()` and `inject_input()` answer only true or
/// false, and an input request reports nothing about what it touched. An
/// editor that can say why it refused, and which element an input reached,
/// implements this interface beside `EditorAutomation` on the same object. A
/// caller finds it with `automation_requests_of()`; an editor without it is
/// still reachable through the two `EditorAutomation` members, with coarser
/// statuses. It is a separate interface rather than new `EditorAutomation`
/// members so an editor built against the earlier header keeps its vtable.
///
/// `pulp.editor-automation/2` (clap_editor_automation.h) forwards both calls
/// to it, and its status values are that extension's status codes. Every
/// member runs on the host's main thread.

#include <pulp/format/editor_host.hpp>

#include <cstdint>
#include <string>
#include <string_view>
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

class EditorAutomationRequests {
  public:
    /// Answers a JSON query about the editor (the element tree, for one that
    /// supports it).
    virtual AutomationResult observe_request(std::string_view query_json) = 0;
    /// Applies one synthetic input request; on `ok` the reply names the
    /// element the input reached.
    virtual AutomationResult input_request(std::string_view request_json) = 0;

  protected:
    ~EditorAutomationRequests() = default;
};

/// The status-reporting interface of `automation`, or null when its editor
/// does not implement one.
inline EditorAutomationRequests* automation_requests_of(EditorAutomation* automation) {
    return dynamic_cast<EditorAutomationRequests*>(automation);
}

} // namespace pulp::format
