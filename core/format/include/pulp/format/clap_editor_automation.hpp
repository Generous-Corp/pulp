#pragma once

// The plug-in side of the pulp.editor-automation CLAP extensions, whose ABI
// is clap_editor_automation.h. The entry (clap_entry.hpp) returns these tables
// from get_extension() only in a plug-in configured with
// PULP_EDITOR_AUTOMATION_EXTENSION=ON; with the option off this header
// declares the ABI and compiles no forwarder.
//
// The forwarders reach the open contract editor's EditorAutomation. For /2
// they use its EditorAutomationRequests form when the editor implements one
// (editor_automation_requests.hpp), and otherwise the plain observe() and
// inject_input(), whose failures report as UNSUPPORTED or REFUSED.

#include <pulp/format/clap_editor_automation.h>
#include <pulp/format/editor_automation_requests.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <new>
#include <string>
#include <vector>

static_assert(offsetof(pulp_clap_plugin_editor_automation_2_t, capture_png) ==
              offsetof(pulp_clap_plugin_editor_automation_t, capture_png));
static_assert(offsetof(pulp_clap_plugin_editor_automation_2_t, free_png) ==
              offsetof(pulp_clap_plugin_editor_automation_t, free_png));

static_assert(static_cast<std::int32_t>(pulp::format::AutomationStatus::ok) ==
              PULP_EDITOR_AUTOMATION_OK);
static_assert(static_cast<std::int32_t>(pulp::format::AutomationStatus::invalid_argument) ==
              PULP_EDITOR_AUTOMATION_INVALID_ARGUMENT);
static_assert(static_cast<std::int32_t>(pulp::format::AutomationStatus::wrong_thread) ==
              PULP_EDITOR_AUTOMATION_WRONG_THREAD);
static_assert(static_cast<std::int32_t>(pulp::format::AutomationStatus::no_editor) ==
              PULP_EDITOR_AUTOMATION_NO_EDITOR);
static_assert(static_cast<std::int32_t>(pulp::format::AutomationStatus::unsupported) ==
              PULP_EDITOR_AUTOMATION_UNSUPPORTED);
static_assert(static_cast<std::int32_t>(pulp::format::AutomationStatus::bad_request) ==
              PULP_EDITOR_AUTOMATION_BAD_REQUEST);
static_assert(static_cast<std::int32_t>(pulp::format::AutomationStatus::unknown_request) ==
              PULP_EDITOR_AUTOMATION_UNKNOWN_REQUEST);
static_assert(static_cast<std::int32_t>(pulp::format::AutomationStatus::missed) ==
              PULP_EDITOR_AUTOMATION_MISSED);
static_assert(static_cast<std::int32_t>(pulp::format::AutomationStatus::refused) ==
              PULP_EDITOR_AUTOMATION_REFUSED);
static_assert(static_cast<std::int32_t>(pulp::format::AutomationStatus::internal_error) ==
              PULP_EDITOR_AUTOMATION_INTERNAL_ERROR);

#if defined(PULP_EDITOR_AUTOMATION_EXTENSION)

#include <pulp/format/clap_contract_gui.hpp>
#include <pulp/format/contract_editor_session.hpp>

namespace pulp::format::clap_adapter {

inline ::pulp::format::EditorAutomation* editor_automation_of(const clap_plugin_t* plugin) {
    auto* session = plugin != nullptr ? contract_gui_session(plugin) : nullptr;
    auto* editor = session != nullptr ? session->editor() : nullptr;
    return editor != nullptr ? editor->automation() : nullptr;
}

inline bool editor_automation_capture_png(const clap_plugin_t* plugin, uint8_t** data,
                                          size_t* size) {
    // Every out-parameter is nulled on entry, so a host may free unconditionally
    // after a failed capture.
    if (data != nullptr)
        *data = nullptr;
    if (size != nullptr)
        *size = 0;
    if (plugin == nullptr || data == nullptr || size == nullptr)
        return false;
    try {
        if (!contract_gui_on_main_thread(plugin))
            return false;
        auto* automation = editor_automation_of(plugin);
        if (automation == nullptr)
            return false;
        std::vector<std::uint8_t> png;
        if (!automation->capture_png(png) || png.empty())
            return false;
        auto* out = new std::uint8_t[png.size()];
        std::memcpy(out, png.data(), png.size());
        *data = out;
        *size = png.size();
        return true;
    } catch (...) {
        return false;
    }
}

inline void editor_automation_free_png(const clap_plugin_t*, uint8_t* data) {
    delete[] data;
}

inline const pulp_clap_plugin_editor_automation_t* editor_automation_extension() {
    static const pulp_clap_plugin_editor_automation_t ext = {
        .capture_png = editor_automation_capture_png,
        .free_png = editor_automation_free_png,
    };
    return &ext;
}

/// A NUL-terminated copy the host releases with free_text(), or null when it
/// cannot be allocated.
inline char* editor_automation_copy_text(const std::string& text) noexcept {
    auto* out = new (std::nothrow) char[text.size() + 1];
    if (out != nullptr)
        std::memcpy(out, text.c_str(), text.size() + 1);
    return out;
}

/// Hands `result` to the host's out-parameters and returns its status.
inline int32_t editor_automation_deliver(const AutomationResult& result, char** reply_json,
                                         char** error) noexcept {
    if (result.status == AutomationStatus::ok) {
        if (reply_json != nullptr) {
            *reply_json = editor_automation_copy_text(result.reply_json);
            if (*reply_json == nullptr) {
                if (error != nullptr)
                    *error = editor_automation_copy_text("out of memory");
                return PULP_EDITOR_AUTOMATION_INTERNAL_ERROR;
            }
        }
        return PULP_EDITOR_AUTOMATION_OK;
    }
    if (error != nullptr)
        *error = editor_automation_copy_text(result.error);
    return static_cast<int32_t>(result.status);
}

enum class EditorAutomationCall { observe, input };

/// The shared body of observe() and inject_input(): checks the arguments and
/// thread, finds the editor, and turns any exception into INTERNAL_ERROR.
inline int32_t editor_automation_call(EditorAutomationCall call, const clap_plugin_t* plugin,
                                      const char* request_json, char** reply_json,
                                      char** error) noexcept {
    if (reply_json != nullptr)
        *reply_json = nullptr;
    if (error != nullptr)
        *error = nullptr;
    try {
        if (plugin == nullptr)
            return editor_automation_deliver(
                AutomationResult::failure(AutomationStatus::invalid_argument, "plugin is null"),
                reply_json, error);
        if (call == EditorAutomationCall::observe && reply_json == nullptr)
            return editor_automation_deliver(
                AutomationResult::failure(AutomationStatus::invalid_argument, "reply_json is null"),
                reply_json, error);
        if (!contract_gui_on_main_thread(plugin))
            return editor_automation_deliver(
                AutomationResult::failure(AutomationStatus::wrong_thread,
                                          "called off the main thread"),
                reply_json, error);
        auto* automation = editor_automation_of(plugin);
        if (automation == nullptr)
            return editor_automation_deliver(
                AutomationResult::failure(AutomationStatus::no_editor, "no editor is open"),
                reply_json, error);
        const std::string_view request = request_json != nullptr ? request_json : "";
        if (auto* requests = automation_requests_of(automation)) {
            return editor_automation_deliver(call == EditorAutomationCall::observe
                                                 ? requests->observe_request(request)
                                                 : requests->input_request(request),
                                             reply_json, error);
        }
        std::string text;
        if (call == EditorAutomationCall::observe) {
            if (!automation->observe(request, text))
                return editor_automation_deliver(
                    AutomationResult::failure(AutomationStatus::unsupported,
                                              "the editor did not answer the query"),
                    reply_json, error);
            return editor_automation_deliver(AutomationResult::success(std::move(text)), reply_json,
                                             error);
        }
        // An editor without EditorAutomationRequests delivers the input but
        // cannot say what it reached, so its reply names no element: `hit` is
        // null, as documented in clap_editor_automation.h.
        if (!automation->inject_input(request, text))
            return editor_automation_deliver(
                AutomationResult::failure(AutomationStatus::refused, std::move(text)), reply_json,
                error);
        return editor_automation_deliver(
            AutomationResult::success(
                "{\"schema\": \"pulp.editor-automation.input/1\", \"hit\": null}"),
            reply_json, error);
    } catch (const std::exception& e) {
        return editor_automation_deliver(
            AutomationResult::failure(AutomationStatus::internal_error, e.what()), reply_json,
            error);
    } catch (...) {
        return editor_automation_deliver(
            AutomationResult::failure(AutomationStatus::internal_error, "unknown exception"),
            reply_json, error);
    }
}

inline int32_t editor_automation_observe(const clap_plugin_t* plugin, const char* query_json,
                                         char** reply_json, char** error) {
    return editor_automation_call(EditorAutomationCall::observe, plugin, query_json, reply_json,
                                  error);
}

inline int32_t editor_automation_inject_input(const clap_plugin_t* plugin, const char* request_json,
                                              char** reply_json, char** error) {
    return editor_automation_call(EditorAutomationCall::input, plugin, request_json, reply_json,
                                  error);
}

inline void editor_automation_free_text(const clap_plugin_t*, char* text) {
    delete[] text;
}

inline const pulp_clap_plugin_editor_automation_2_t* editor_automation_extension_2() {
    static const pulp_clap_plugin_editor_automation_2_t ext = {
        .capture_png = editor_automation_capture_png,
        .free_png = editor_automation_free_png,
        .observe = editor_automation_observe,
        .inject_input = editor_automation_inject_input,
        .free_text = editor_automation_free_text,
    };
    return &ext;
}

} // namespace pulp::format::clap_adapter

#endif // PULP_EDITOR_AUTOMATION_EXTENSION
