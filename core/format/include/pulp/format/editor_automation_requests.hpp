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

#include <pulp/format/editor_automation_result.hpp>
#include <pulp/format/editor_host.hpp>

#include <string_view>

namespace pulp::format {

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
