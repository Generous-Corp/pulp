#pragma once

/// @file editor_automation.hpp
/// `EditorAutomation`, the optional automation surface of an editor
/// (editor_host.hpp). Kept apart from the editor-host headers so a tool that
/// only drives an editor it was handed (a probe holding an editor from a
/// loaded plug-in) needs none of the parameter or descriptor headers.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pulp::format {

/// Optional automation surface of an editor, so tooling (the `pulp control`
/// UI tools, tests) can see and drive any editor whatever draws it. Requests
/// and replies are JSON text. Each member reports false when the editor does
/// not support it. Main thread.
class EditorAutomation {
  public:
    virtual ~EditorAutomation() = default;

    /// Encode the editor's current frame as PNG into `png`.
    virtual bool capture_png(std::vector<std::uint8_t>& /*png*/) {
        return false;
    }
    /// Apply one synthetic input request (a click, drag, key or text entry
    /// described as JSON). On failure `error` says why.
    virtual bool inject_input(std::string_view /*request_json*/, std::string& error) {
        error = "input injection is not supported by this editor";
        return false;
    }
    /// Answer an observation query (for example the element tree, or one
    /// element's state) with a JSON snapshot in `reply_json`.
    virtual bool observe(std::string_view /*query_json*/, std::string& /*reply_json*/) {
        return false;
    }
};

} // namespace pulp::format
