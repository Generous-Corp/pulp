#pragma once

#include <clap/host.h>

// Optional probe host extension for embedded editors. Report a frame containing
// mounted editor content after a successful CPU draw or GPU submission, on the
// GUI thread, after set_parent and before hide/destroy. Never report a clear,
// placeholder, or failed draw. Report every content frame so the host can
// detect path changes. Strings are UTF-8 and borrowed for the call.
#define EDITOR_AB_CONTENT_EXT "org.pulp.editor-ab-content/1"

typedef struct editor_ab_content_host {
    // backend names the actual renderer. path is "cpu-raster" or "gpu".
    // adapter_class is "none" for CPU raster (adapter_name must be "none"),
    // "warp" for D3D WARP, "hardware" for hardware, or "software" otherwise.
    // GPU fields describe the rendering device, not the default display adapter.
    void(CLAP_ABI* frame)(const clap_host_t* host, const char* backend, const char* path,
                          const char* adapter_name, const char* adapter_class);
} editor_ab_content_host_t;
