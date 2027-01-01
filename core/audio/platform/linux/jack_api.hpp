#pragma once

#ifndef __linux__
#error "jack_api.hpp is Linux-only"
#endif

#include <jack/jack.h>

namespace pulp::audio::linux_platform {

/// The JACK client functions Pulp calls, resolved from libjack at run time.
///
/// Linking libjack would make every plug-in and app built with the SDK need its
/// development package to link, and the library itself to start, including on
/// machines that only use ALSA. The types come from JACK's headers; only the
/// library is optional.
struct JackApi {
    decltype(&::jack_client_open) client_open = nullptr;
    decltype(&::jack_client_close) client_close = nullptr;
    decltype(&::jack_set_process_callback) set_process_callback = nullptr;
    decltype(&::jack_on_shutdown) on_shutdown = nullptr;
    decltype(&::jack_activate) activate = nullptr;
    decltype(&::jack_deactivate) deactivate = nullptr;
    decltype(&::jack_port_register) port_register = nullptr;
    decltype(&::jack_port_name) port_name = nullptr;
    decltype(&::jack_port_connected) port_connected = nullptr;
    decltype(&::jack_port_get_buffer) port_get_buffer = nullptr;
    decltype(&::jack_port_get_latency_range) port_get_latency_range = nullptr;
    decltype(&::jack_port_set_latency_range) port_set_latency_range = nullptr;
    decltype(&::jack_get_ports) get_ports = nullptr;
    decltype(&::jack_connect) connect = nullptr;
    decltype(&::jack_free) free = nullptr;
    decltype(&::jack_get_sample_rate) get_sample_rate = nullptr;
    decltype(&::jack_get_buffer_size) get_buffer_size = nullptr;

    // Older servers lack these two; both are null unless both exist.
    decltype(&::jack_set_latency_callback) set_latency_callback = nullptr;
    decltype(&::jack_recompute_total_latencies) recompute_total_latencies = nullptr;
};

/// The loaded library, or null when libjack is not installed or lacks a
/// function Pulp needs. Loads on the first call, so never call it first from
/// the audio thread. The library stays loaded: JACK runs threads of its own.
const JackApi* jack_api() noexcept;

} // namespace pulp::audio::linux_platform
