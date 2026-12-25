#include "jack_api.hpp"

#include <dlfcn.h>

namespace pulp::audio::linux_platform {

namespace {

template <typename Fn> bool resolve(void* library, const char* name, Fn& out) noexcept {
    out = reinterpret_cast<Fn>(dlsym(library, name));
    return out != nullptr;
}

bool load(JackApi& api) noexcept {
    // The soname, not the libjack.so link that only development packages carry.
    void* lib = dlopen("libjack.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!lib)
        return false;

    const bool complete = resolve(lib, "jack_client_open", api.client_open) &&
                          resolve(lib, "jack_client_close", api.client_close) &&
                          resolve(lib, "jack_set_process_callback", api.set_process_callback) &&
                          resolve(lib, "jack_on_shutdown", api.on_shutdown) &&
                          resolve(lib, "jack_activate", api.activate) &&
                          resolve(lib, "jack_deactivate", api.deactivate) &&
                          resolve(lib, "jack_port_register", api.port_register) &&
                          resolve(lib, "jack_port_name", api.port_name) &&
                          resolve(lib, "jack_port_connected", api.port_connected) &&
                          resolve(lib, "jack_port_get_buffer", api.port_get_buffer) &&
                          resolve(lib, "jack_port_get_latency_range", api.port_get_latency_range) &&
                          resolve(lib, "jack_port_set_latency_range", api.port_set_latency_range) &&
                          resolve(lib, "jack_get_ports", api.get_ports) &&
                          resolve(lib, "jack_connect", api.connect) &&
                          resolve(lib, "jack_free", api.free) &&
                          resolve(lib, "jack_get_sample_rate", api.get_sample_rate) &&
                          resolve(lib, "jack_get_buffer_size", api.get_buffer_size);
    if (!complete) {
        dlclose(lib);
        return false;
    }
    if (!resolve(lib, "jack_set_latency_callback", api.set_latency_callback) ||
        !resolve(lib, "jack_recompute_total_latencies", api.recompute_total_latencies)) {
        api.set_latency_callback = nullptr;
        api.recompute_total_latencies = nullptr;
    }
    return true;
}

} // namespace

const JackApi* jack_api() noexcept {
    static JackApi api;
    static const bool loaded = load(api);
    return loaded ? &api : nullptr;
}

} // namespace pulp::audio::linux_platform
