/* clap_editor_automation.h is the ABI a host in any language declares from,
 * so it must compile as C with nothing but the CLAP headers. */

#include <pulp/format/clap_editor_automation.h>

#include <stddef.h>
#include <string.h>

_Static_assert(offsetof(pulp_clap_plugin_editor_automation_2_t, capture_png) ==
                   offsetof(pulp_clap_plugin_editor_automation_t, capture_png),
               "/2 starts with /1's capture_png");
_Static_assert(offsetof(pulp_clap_plugin_editor_automation_2_t, free_png) ==
                   offsetof(pulp_clap_plugin_editor_automation_t, free_png),
               "/2 keeps /1's free_png at the same offset");
_Static_assert(PULP_EDITOR_AUTOMATION_OK == 0, "OK is zero");

static int32_t CLAP_ABI observe_stub(const clap_plugin_t *plugin, const char *query_json,
                                     char **reply_json, char **error) {
    (void)plugin;
    (void)query_json;
    *reply_json = NULL;
    if (error != NULL)
        *error = NULL;
    return PULP_EDITOR_AUTOMATION_NO_EDITOR;
}

int main(void) {
    pulp_clap_plugin_editor_automation_2_t ext;
    char *reply = NULL;
    memset(&ext, 0, sizeof ext);
    ext.observe = observe_stub;
    if (ext.observe(NULL, "{}", &reply, NULL) != PULP_EDITOR_AUTOMATION_NO_EDITOR)
        return 1;
    if (strncmp(PULP_CLAP_EXT_EDITOR_AUTOMATION_2, PULP_CLAP_EXT_EDITOR_AUTOMATION_PREFIX,
                strlen(PULP_CLAP_EXT_EDITOR_AUTOMATION_PREFIX)) != 0)
        return 1;
    if (strncmp(PULP_CLAP_EXT_EDITOR_AUTOMATION, PULP_CLAP_EXT_EDITOR_AUTOMATION_PREFIX,
                strlen(PULP_CLAP_EXT_EDITOR_AUTOMATION_PREFIX)) != 0)
        return 1;
    return 0;
}
