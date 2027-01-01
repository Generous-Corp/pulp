#pragma once

/// @file host_track_info.hpp
/// What the host says about the track (channel strip) a plug-in sits on.
///
/// Every field is optional: disengaged means unreported, while an empty
/// string or `false` is reported. Adapters never fill defaults.
///
/// Read it with `Processor::host_track_info()`, or be told with
/// `Processor::on_host_track_info_changed()` or
/// `Processor::subscribe_host_track_info()`. None of these is for the audio
/// thread. Availability differs by format.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace pulp::format {

/// Longest UTF-8 byte length kept for a host-supplied string. Longer strings
/// are cut on a code point boundary.
inline constexpr std::size_t kMaxHostTrackStringBytes = 512;

/// 8-bit sRGB channels with straight alpha. VST3 and CLAP leave colour
/// space unspecified.
struct HostTrackColor {
    std::uint8_t red = 0;
    std::uint8_t green = 0;
    std::uint8_t blue = 0;
    std::uint8_t alpha = 0;

    friend bool operator==(const HostTrackColor&, const HostTrackColor&) = default;
};

/// Where in the channel strip the plug-in is inserted.
enum class HostTrackPluginLocation {
    pre_fader,
    post_fader,
    panner,
};

struct HostTrackInfo {
    /// Track name as shown in the host. UTF-8, without control characters.
    std::optional<std::string> name;
    std::optional<HostTrackColor> color;
    /// Position of the track within `index_namespace`, counted from 1.
    std::optional<std::int64_t> index;
    /// The host's name for the group `index` counts in, such as "Input".
    std::optional<std::string> index_namespace;
    /// Number of audio channels on the track.
    std::optional<std::uint32_t> channel_count;
    std::optional<bool> is_master;
    std::optional<bool> is_return;
    std::optional<bool> is_bus;
    std::optional<HostTrackPluginLocation> plugin_location;

    /// True when the host has reported nothing.
    bool empty() const noexcept {
        return *this == HostTrackInfo{};
    }

    friend bool operator==(const HostTrackInfo&, const HostTrackInfo&) = default;
};

/// Sanitize host UTF-8: replace invalid sequences, remove controls and line
/// separators, stop at NUL, and bound the result to `max_bytes`.
std::string sanitize_host_string(std::string_view text,
                                 std::size_t max_bytes = kMaxHostTrackStringBytes);

/// The same for UTF-16 input of at most `max_units` code units. An unpaired
/// surrogate becomes U+FFFD.
std::string sanitize_host_string_utf16(const char16_t* text, std::size_t max_units,
                                       std::size_t max_bytes = kMaxHostTrackStringBytes);

namespace detail {
struct HostTrackInfoState;
}

/// Registers one callback. Reset waits for calls on another thread, so
/// captured state can then be freed. A callback may reset any subscription
/// on this processor, but must not wait for another thread. Subscriptions
/// may outlive the processor.
class [[nodiscard]] HostTrackInfoSubscription {
  public:
    HostTrackInfoSubscription() = default;
    HostTrackInfoSubscription(HostTrackInfoSubscription&& other) noexcept;
    HostTrackInfoSubscription& operator=(HostTrackInfoSubscription&& other) noexcept;
    HostTrackInfoSubscription(const HostTrackInfoSubscription&) = delete;
    HostTrackInfoSubscription& operator=(const HostTrackInfoSubscription&) = delete;
    ~HostTrackInfoSubscription();

    void reset() noexcept;
    bool active() const noexcept {
        return id_ != 0 && !state_.expired();
    }

  private:
    friend class Processor;
    HostTrackInfoSubscription(std::weak_ptr<detail::HostTrackInfoState> state, std::uint64_t id)
        : state_(std::move(state)), id_(id) {}

    std::weak_ptr<detail::HostTrackInfoState> state_;
    std::uint64_t id_ = 0;
};

/// Keeps one `subscribe_host_name()` callback registered, the same way.
using HostNameSubscription = HostTrackInfoSubscription;

} // namespace pulp::format
