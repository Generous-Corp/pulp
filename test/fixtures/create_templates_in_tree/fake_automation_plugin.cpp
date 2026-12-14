// A CLAP module whose one plug-in offers clap.gui, clap.params and both
// pulp.editor-automation extensions with no Pulp code behind them, so a test
// can run the create-template CLAP probe's --editor, --tree and --drag paths
// against the ABI in pulp/format/clap_editor_automation.h without building a
// plug-in. Every call checks its arguments the way the ABI promises them; a
// caller that passes the wrong number or kind of arguments gets a failure
// status (or a crash), not a pass.

#include <clap/clap.h>
#include <pulp/format/clap_editor_automation.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

constexpr clap_id kGainId = 1;
bool g_editor_open = false;
double g_gain = 0.25;

char* copy_text(const std::string& text) {
    auto* out = static_cast<char*>(std::malloc(text.size() + 1));
    std::memcpy(out, text.c_str(), text.size() + 1);
    return out;
}

// A 33-byte PNG prefix: the signature and an IHDR chunk naming a 32x24 frame.
// The probe reads only these.
const std::uint8_t kFrame[33] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0,  0, 0,
                                 13,   'I', 'H', 'D', 'R',  0,    0,    0,    32, 0, 0,
                                 0,    24,  8,   6,   0,    0,    0,    0,    0,  0, 0};

bool CLAP_ABI capture_png(const clap_plugin_t*, uint8_t** data, size_t* size) {
    if (data != nullptr)
        *data = nullptr;
    if (size != nullptr)
        *size = 0;
    if (data == nullptr || size == nullptr || !g_editor_open)
        return false;
    *data = static_cast<uint8_t*>(std::malloc(sizeof kFrame));
    std::memcpy(*data, kFrame, sizeof kFrame);
    *size = sizeof kFrame;
    return true;
}

void CLAP_ABI free_png(const clap_plugin_t*, uint8_t* data) {
    std::free(data);
}

int32_t CLAP_ABI observe(const clap_plugin_t*, const char* query, char** reply, char** error) {
    if (reply == nullptr)
        return PULP_EDITOR_AUTOMATION_INVALID_ARGUMENT;
    *reply = nullptr;
    if (error != nullptr)
        *error = nullptr;
    if (!g_editor_open)
        return PULP_EDITOR_AUTOMATION_NO_EDITOR;
    if (query == nullptr || std::strcmp(query, "{\"what\":\"tree\"}") != 0) {
        if (error != nullptr)
            *error = copy_text("only the tree query is known here");
        return PULP_EDITOR_AUTOMATION_UNKNOWN_REQUEST;
    }
    char value[32];
    std::snprintf(value, sizeof value, "%g", g_gain);
    *reply = copy_text(std::string("{\"schema\":\"pulp.editor-automation.tree/1\",\"nodes\":[{"
                                   "\"kind\":\"knob\",\"id\":\"gain\",\"value\":") +
                       value + "}]}");
    return PULP_EDITOR_AUTOMATION_OK;
}

int32_t CLAP_ABI inject_input(const clap_plugin_t*, const char* request, char** reply,
                              char** error) {
    if (reply != nullptr)
        *reply = nullptr;
    if (error != nullptr)
        *error = nullptr;
    if (!g_editor_open)
        return PULP_EDITOR_AUTOMATION_NO_EDITOR;
    if (request == nullptr || std::strstr(request, "\"type\":\"drag\"") == nullptr) {
        if (error != nullptr)
            *error = copy_text("only a drag is known here");
        return PULP_EDITOR_AUTOMATION_BAD_REQUEST;
    }
    g_gain += 0.5;
    if (reply != nullptr)
        *reply = copy_text("{\"schema\":\"pulp.editor-automation.input/1\","
                           "\"hit\":{\"id\":\"gain\",\"kind\":\"knob\"}}");
    return PULP_EDITOR_AUTOMATION_OK;
}

void CLAP_ABI free_text(const clap_plugin_t*, char* text) {
    std::free(text);
}

const pulp_clap_plugin_editor_automation_t kAutomation1{capture_png, free_png};
const pulp_clap_plugin_editor_automation_2_t kAutomation2{capture_png, free_png, observe,
                                                          inject_input, free_text};

bool CLAP_ABI gui_is_api_supported(const clap_plugin_t*, const char*, bool floating) {
    return !floating;
}
bool CLAP_ABI gui_get_preferred_api(const clap_plugin_t*, const char**, bool*) {
    return false;
}
bool CLAP_ABI gui_create(const clap_plugin_t*, const char*, bool) {
    g_editor_open = true;
    return true;
}
void CLAP_ABI gui_destroy(const clap_plugin_t*) {
    g_editor_open = false;
}
bool CLAP_ABI gui_set_scale(const clap_plugin_t*, double) {
    return true;
}
bool CLAP_ABI gui_get_size(const clap_plugin_t*, uint32_t* width, uint32_t* height) {
    *width = 320;
    *height = 200;
    return true;
}
bool CLAP_ABI gui_can_resize(const clap_plugin_t*) {
    return false;
}
bool CLAP_ABI gui_get_resize_hints(const clap_plugin_t*, clap_gui_resize_hints_t*) {
    return false;
}
bool CLAP_ABI gui_adjust_size(const clap_plugin_t*, uint32_t*, uint32_t*) {
    return false;
}
bool CLAP_ABI gui_set_size(const clap_plugin_t*, uint32_t, uint32_t) {
    return false;
}
bool CLAP_ABI gui_set_parent(const clap_plugin_t*, const clap_window_t*) {
    return true;
}
bool CLAP_ABI gui_set_transient(const clap_plugin_t*, const clap_window_t*) {
    return false;
}
void CLAP_ABI gui_suggest_title(const clap_plugin_t*, const char*) {}
bool CLAP_ABI gui_show(const clap_plugin_t*) {
    return true;
}
bool CLAP_ABI gui_hide(const clap_plugin_t*) {
    return true;
}

const clap_plugin_gui_t kGui{gui_is_api_supported,
                             gui_get_preferred_api,
                             gui_create,
                             gui_destroy,
                             gui_set_scale,
                             gui_get_size,
                             gui_can_resize,
                             gui_get_resize_hints,
                             gui_adjust_size,
                             gui_set_size,
                             gui_set_parent,
                             gui_set_transient,
                             gui_suggest_title,
                             gui_show,
                             gui_hide};

uint32_t CLAP_ABI params_count(const clap_plugin_t*) {
    return 1;
}
bool CLAP_ABI params_get_info(const clap_plugin_t*, uint32_t index, clap_param_info_t* info) {
    if (index != 0)
        return false;
    std::memset(info, 0, sizeof *info);
    info->id = kGainId;
    std::strncpy(info->name, "Gain", sizeof info->name - 1);
    info->min_value = 0.0;
    info->max_value = 1.0;
    info->default_value = 0.25;
    return true;
}
bool CLAP_ABI params_get_value(const clap_plugin_t*, clap_id id, double* value) {
    if (id != kGainId)
        return false;
    *value = g_gain;
    return true;
}
bool CLAP_ABI params_value_to_text(const clap_plugin_t*, clap_id, double, char*, uint32_t) {
    return false;
}
bool CLAP_ABI params_text_to_value(const clap_plugin_t*, clap_id, const char*, double*) {
    return false;
}
void CLAP_ABI params_flush(const clap_plugin_t*, const clap_input_events_t*,
                           const clap_output_events_t*) {}

const clap_plugin_params_t kParams{params_count,         params_get_info,      params_get_value,
                                   params_value_to_text, params_text_to_value, params_flush};

const void* CLAP_ABI plugin_get_extension(const clap_plugin_t*, const char* id) {
    if (std::strcmp(id, CLAP_EXT_GUI) == 0)
        return &kGui;
    if (std::strcmp(id, CLAP_EXT_PARAMS) == 0)
        return &kParams;
    if (std::strcmp(id, PULP_CLAP_EXT_EDITOR_AUTOMATION) == 0)
        return &kAutomation1;
    if (std::strcmp(id, PULP_CLAP_EXT_EDITOR_AUTOMATION_2) == 0)
        return &kAutomation2;
    return nullptr;
}

bool CLAP_ABI plugin_init(const clap_plugin_t*) {
    return true;
}
void CLAP_ABI plugin_destroy(const clap_plugin_t*) {}
bool CLAP_ABI plugin_activate(const clap_plugin_t*, double, uint32_t, uint32_t) {
    return true;
}
void CLAP_ABI plugin_deactivate(const clap_plugin_t*) {}
bool CLAP_ABI plugin_start_processing(const clap_plugin_t*) {
    return true;
}
void CLAP_ABI plugin_stop_processing(const clap_plugin_t*) {}
void CLAP_ABI plugin_reset(const clap_plugin_t*) {}
clap_process_status CLAP_ABI plugin_process(const clap_plugin_t*, const clap_process_t*) {
    return CLAP_PROCESS_CONTINUE;
}
void CLAP_ABI plugin_on_main_thread(const clap_plugin_t*) {}

const char* const kFeatures[] = {CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, nullptr};
const clap_plugin_descriptor_t kDescriptor{CLAP_VERSION_INIT,
                                           "dev.pulp.test.fake-automation",
                                           "Fake Automation",
                                           "Pulp",
                                           "",
                                           "",
                                           "",
                                           "1.0.0",
                                           "",
                                           kFeatures};

clap_plugin_t g_plugin{&kDescriptor,
                       nullptr,
                       plugin_init,
                       plugin_destroy,
                       plugin_activate,
                       plugin_deactivate,
                       plugin_start_processing,
                       plugin_stop_processing,
                       plugin_reset,
                       plugin_process,
                       plugin_get_extension,
                       plugin_on_main_thread};

uint32_t CLAP_ABI factory_count(const clap_plugin_factory_t*) {
    return 1;
}
const clap_plugin_descriptor_t* CLAP_ABI factory_descriptor(const clap_plugin_factory_t*,
                                                            uint32_t index) {
    return index == 0 ? &kDescriptor : nullptr;
}
const clap_plugin_t* CLAP_ABI factory_create(const clap_plugin_factory_t*, const clap_host_t*,
                                             const char* id) {
    return std::strcmp(id, kDescriptor.id) == 0 ? &g_plugin : nullptr;
}
const clap_plugin_factory_t kFactory{factory_count, factory_descriptor, factory_create};

bool CLAP_ABI entry_init(const char*) {
    return true;
}
void CLAP_ABI entry_deinit() {}
const void* CLAP_ABI entry_get_factory(const char* id) {
    return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &kFactory : nullptr;
}

} // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry{CLAP_VERSION_INIT, entry_init,
                                                            entry_deinit, entry_get_factory};
