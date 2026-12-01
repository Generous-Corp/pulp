/* pulp.editor-automation: an opt-in CLAP extension through which a host
 * process captures, observes and drives a plug-in's open editor.
 *
 * C, so a host in any language declares the ABI from this file rather than
 * copying it. It includes nothing but <clap/plugin.h>.
 *
 * It is a test-automation seam, not a product feature. A plug-in offers it
 * only when configured with PULP_EDITOR_AUTOMATION_EXTENSION=ON (default OFF),
 * and `pulp ship` refuses to sign or package a binary that carries either id.
 *
 * Both ids are versioned the way CLAP versions an extension: a change to a
 * struct is a new id, and /1 is unchanged by /2. The first two members of /2
 * are /1's, at the same offsets.
 *
 * Threads: every call is [main-thread], like every clap_plugin_gui call. When
 * the host offers clap.thread-check, a call from another thread is refused
 * with PULP_EDITOR_AUTOMATION_WRONG_THREAD. Calls are synchronous and not
 * reentrant: while one runs, the plug-in may call the host back (a parameter
 * flush request, a resize request), and the host must not call into this
 * extension from those callbacks.
 *
 * Strings: every string passed in or returned is UTF-8 and NUL-terminated. A
 * null query or request means the empty string. Every out-parameter is set to
 * null on entry, so a host may free them unconditionally after any call. A
 * returned string belongs to the host until it passes it to free_text(), and
 * stays valid after the editor closes. free_text(plugin, NULL) does nothing.
 *
 * Status: observe() and inject_input() return one of the
 * PULP_EDITOR_AUTOMATION_* status codes below. On anything but OK, *error
 * names the reason (when error is not null) and *reply_json is null. No
 * exception crosses this boundary: a failure inside the plug-in is
 * PULP_EDITOR_AUTOMATION_INTERNAL_ERROR.
 *
 * The JSON payloads are PROVISIONAL. Each reply carries a "schema" member;
 * until a release states it stable, the payload may change under the same
 * extension id with a new "schema" value, and a host must check it. The
 * payloads are described in docs/guides/editor-host-contract.md.
 */

#ifndef PULP_FORMAT_CLAP_EDITOR_AUTOMATION_H
#define PULP_FORMAT_CLAP_EDITOR_AUTOMATION_H

#include <clap/plugin.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PULP_CLAP_EXT_EDITOR_AUTOMATION "pulp.editor-automation/1"
#define PULP_CLAP_EXT_EDITOR_AUTOMATION_2 "pulp.editor-automation/2"

/* The id prefix every revision shares; packaging refuses a binary carrying it. */
#define PULP_CLAP_EXT_EDITOR_AUTOMATION_PREFIX "pulp.editor-automation/"

typedef struct pulp_clap_plugin_editor_automation {
    /* [main-thread] Encodes the open editor's current frame as PNG. On success
     * returns true and sets *data and *size to a buffer the host releases with
     * free_png(). Sets *data to null and *size to 0 on entry, so on false
     * (no editor is open, or it cannot capture) both read as empty. */
    bool(CLAP_ABI* capture_png)(const clap_plugin_t* plugin, uint8_t** data, size_t* size);

    /* [main-thread] Releases a buffer returned by capture_png(). */
    void(CLAP_ABI* free_png)(const clap_plugin_t* plugin, uint8_t* data);
} pulp_clap_plugin_editor_automation_t;

/* Status codes of observe() and inject_input(). */
enum {
    PULP_EDITOR_AUTOMATION_OK = 0,
    /* A pointer argument the call needs (plugin, reply_json) is null. */
    PULP_EDITOR_AUTOMATION_INVALID_ARGUMENT = 1,
    /* Called off the main thread (only detected when the host offers
     * clap.thread-check). */
    PULP_EDITOR_AUTOMATION_WRONG_THREAD = 2,
    /* No editor is open: call clap_plugin_gui create() first. */
    PULP_EDITOR_AUTOMATION_NO_EDITOR = 3,
    /* The open editor does not support this call at all. */
    PULP_EDITOR_AUTOMATION_UNSUPPORTED = 4,
    /* The request is not JSON, has the wrong shape, an unknown member, or a
     * value out of range. Nothing was applied. */
    PULP_EDITOR_AUTOMATION_BAD_REQUEST = 5,
    /* A well-formed request this editor does not know (a query "what" or an
     * input "type"). Nothing was applied. */
    PULP_EDITOR_AUTOMATION_UNKNOWN_REQUEST = 6,
    /* The input's start point hits no element that takes input (empty space,
     * a hidden or disabled view, or outside the editor). Nothing was
     * applied. */
    PULP_EDITOR_AUTOMATION_MISSED = 7,
    /* The editor refused for another reason; *error says which. */
    PULP_EDITOR_AUTOMATION_REFUSED = 8,
    /* The plug-in failed while handling the call. */
    PULP_EDITOR_AUTOMATION_INTERNAL_ERROR = 9
};

typedef struct pulp_clap_plugin_editor_automation_2 {
    /* [main-thread] As /1. */
    bool(CLAP_ABI* capture_png)(const clap_plugin_t* plugin, uint8_t** data, size_t* size);

    /* [main-thread] As /1. */
    void(CLAP_ABI* free_png)(const clap_plugin_t* plugin, uint8_t* data);

    /* [main-thread] Answers a JSON query about the open editor. On OK sets
     * *reply_json to the JSON reply. reply_json must not be null; error may
     * be. */
    int32_t(CLAP_ABI* observe)(const clap_plugin_t* plugin, const char* query_json,
                               char** reply_json, char** error);

    /* [main-thread] Applies one synthetic input request to the open editor,
     * the way a pointer would. On OK the input was delivered, and
     * *reply_json (when reply_json is not null) is
     * {"schema":"pulp.editor-automation.input/1","hit":...}: `hit` names the
     * element the input reached ({"id":...,"kind":...}), or is null when the
     * editor delivered the input but cannot say which element it reached. */
    int32_t(CLAP_ABI* inject_input)(const clap_plugin_t* plugin, const char* request_json,
                                    char** reply_json, char** error);

    /* [main-thread] Releases a string returned by observe() or
     * inject_input(). Null does nothing. */
    void(CLAP_ABI* free_text)(const clap_plugin_t* plugin, char* text);
} pulp_clap_plugin_editor_automation_2_t;

#ifdef __cplusplus
}
#endif

#endif /* PULP_FORMAT_CLAP_EDITOR_AUTOMATION_H */
