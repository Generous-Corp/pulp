#pragma once

// Opt-in CLAP extension that lets a host process capture the open editor's
// current frame from a shipped plug-in binary.
//
// The editor-host contract already has `EditorAutomation::capture_png()`, but
// a built plug-in exports only `clap_entry`, so an out-of-process-linked host
// cannot reach the session that owns it. This extension forwards to it. It is
// a test-automation seam, not a product feature: it exists only in plug-ins
// configured with PULP_EDITOR_AUTOMATION_EXTENSION=ON (default OFF), and with
// the option off none of this code is compiled into the plug-in.
//
// Both calls are main-thread, like every clap_plugin_gui call. Neither runs on
// or touches the audio thread.

#include <pulp/format/clap_contract_gui.hpp>
#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/editor_host.hpp>

#include <clap/clap.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#define PULP_CLAP_EXT_EDITOR_AUTOMATION "pulp.editor-automation/1"

typedef struct pulp_clap_plugin_editor_automation {
    // Encodes the open editor's current frame as PNG. On success returns true
    // and sets `*data` / `*size` to a buffer the caller releases with
    // free_png(). Returns false, leaving the outputs untouched, when no editor
    // is open or it cannot capture.
    bool (*capture_png)(const clap_plugin_t* plugin, uint8_t** data, size_t* size);
    // Releases a buffer returned by capture_png().
    void (*free_png)(const clap_plugin_t* plugin, uint8_t* data);
} pulp_clap_plugin_editor_automation_t;

// The same seam with the editor's observation and input surface as well, for a
// host that checks what the editor shows and drives it. Both calls forward to
// the open editor's EditorAutomation and are main-thread. `observe` answers a
// JSON query (the element tree, for an editor that supports it) with a JSON
// reply; `inject_input` applies one synthetic input request and, on failure,
// sets `*error`. Every returned string is released with free_text().
#define PULP_CLAP_EXT_EDITOR_AUTOMATION_2 "pulp.editor-automation/2"

typedef struct pulp_clap_plugin_editor_automation_2 {
    bool (*capture_png)(const clap_plugin_t* plugin, uint8_t** data, size_t* size);
    void (*free_png)(const clap_plugin_t* plugin, uint8_t* data);
    bool (*observe)(const clap_plugin_t* plugin, const char* query_json, char** reply_json);
    bool (*inject_input)(const clap_plugin_t* plugin, const char* request_json, char** error);
    void (*free_text)(const clap_plugin_t* plugin, char* text);
} pulp_clap_plugin_editor_automation_2_t;

#if defined(PULP_EDITOR_AUTOMATION_EXTENSION)

namespace pulp::format::clap_adapter {

inline bool editor_automation_capture_png(const clap_plugin_t* plugin, uint8_t** data,
                                          size_t* size) {
    if (plugin == nullptr || data == nullptr || size == nullptr)
        return false;
    auto* session = contract_gui_session(plugin);
    auto* editor = session != nullptr ? session->editor() : nullptr;
    auto* automation = editor != nullptr ? editor->automation() : nullptr;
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

inline ::pulp::format::EditorAutomation* editor_automation_of(const clap_plugin_t* plugin) {
    auto* session = plugin != nullptr ? contract_gui_session(plugin) : nullptr;
    auto* editor = session != nullptr ? session->editor() : nullptr;
    return editor != nullptr ? editor->automation() : nullptr;
}

inline char* editor_automation_copy_text(const std::string& text) {
    auto* out = new char[text.size() + 1];
    std::memcpy(out, text.c_str(), text.size() + 1);
    return out;
}

inline bool editor_automation_observe(const clap_plugin_t* plugin, const char* query_json,
                                      char** reply_json) {
    auto* automation = editor_automation_of(plugin);
    if (automation == nullptr || reply_json == nullptr)
        return false;
    std::string reply;
    if (!automation->observe(query_json != nullptr ? query_json : "", reply))
        return false;
    *reply_json = editor_automation_copy_text(reply);
    return true;
}

inline bool editor_automation_inject_input(const clap_plugin_t* plugin, const char* request_json,
                                           char** error) {
    auto* automation = editor_automation_of(plugin);
    std::string message;
    bool ok = false;
    if (automation == nullptr)
        message = "no editor is open";
    else
        ok = automation->inject_input(request_json != nullptr ? request_json : "", message);
    if (!ok && error != nullptr)
        *error = editor_automation_copy_text(message);
    return ok;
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
