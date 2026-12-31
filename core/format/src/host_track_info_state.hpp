#pragma once

// What one Processor knows about its host, kept beside Processor by
// host_track_info.cpp. It leaves processor.hpp out on purpose, so that file
// need not compile it; the Processor members are in processor_f64.cpp.

#include <pulp/format/host_track_info.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace pulp::format::detail {

struct HostTrackInfoState {
    struct Listener {
        std::uint64_t id = 0;
        std::shared_ptr<std::function<void(const HostTrackInfo&)>> callback;
    };

    struct NameListener {
        std::uint64_t id = 0;
        std::shared_ptr<std::function<void(const std::string&)>> callback;
    };

    /// Held while a subscriber is checked and called, one at a time, and taken
    /// by reset() after removing one: when reset() returns, that callback is not
    /// running on another thread. Recursive, so a callback may unsubscribe or
    /// publish. Take it before `mutex`, never while holding `mutex`.
    std::recursive_mutex delivery_mutex;
    /// Guards everything below. Never held while calling out.
    std::mutex mutex;
    HostTrackInfo info;
    std::uint64_t generation = 0;
    // The hosting application's name. Separate from `info`: adapters replace
    // that wholesale on every track change.
    std::string host_name;
    std::uint64_t host_name_generation = 0;
    std::vector<NameListener> name_listeners;
    std::uint64_t next_id = 1;
    std::vector<Listener> listeners;

    bool is_listening(std::uint64_t id) {
        for (const auto& listener : listeners)
            if (listener.id == id)
                return true;
        return false;
    }
};

/// Null when nothing was ever stored for `owner`.
std::shared_ptr<HostTrackInfoState> find_state(const void* owner);
std::shared_ptr<HostTrackInfoState> obtain_state(const void* owner);
void release_host_track_info(const void* owner);

} // namespace pulp::format::detail
