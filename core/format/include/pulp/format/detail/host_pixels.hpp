#pragma once

// The one place an editor size changes units. Editors, ContractEditorSession
// and every PluginViewHost work in logical pixels. A VST3 or CLAP host talks
// physical pixels to a Win32 or X11 editor and logical points to a Cocoa one
// (CLAP's gui.h says so per window API), so an adapter converts each size it
// takes from or gives to the host here, and nowhere else.

#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>

namespace pulp::format::detail {

enum class HostPixelUnits : std::uint8_t { logical, physical };

/// Replaces `host_pixel_units()`, so the physical path is testable on macOS.
inline std::optional<HostPixelUnits>& host_pixel_units_for_testing() {
    static std::optional<HostPixelUnits> units;
    return units;
}

/// What a plug-in host's editor sizes mean on this platform.
inline HostPixelUnits host_pixel_units() {
    if (const auto& forced = host_pixel_units_for_testing())
        return *forced;
#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
    return HostPixelUnits::physical;
#else
    return HostPixelUnits::logical;
#endif
}

struct PixelSize {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    friend bool operator==(const PixelSize&, const PixelSize&) = default;
};

/// Converts between an editor's logical size and its host's units.
///
/// Rounding is to nearest, which survives logical -> physical -> logical at any
/// scale of 1 or more, but not physical -> logical -> physical (1000 px at 1.5
/// is 667 logical, which is 1001 px), nor either way below 1. So it remembers
/// the last pair the two sides agreed on and answers with that pair exactly.
/// Then an editor's own request is recognized when the host acknowledges it,
/// and a host reads back the size it set.
class HostPixels {
  public:
    HostPixels() = default;
    // A copy would share `alive_` and outlive the window's owner with it.
    HostPixels(const HostPixels&) = delete;
    HostPixels& operator=(const HostPixels&) = delete;

    struct Agreed {
        PixelSize logical;
        PixelSize host;
        double scale = 1.0;
    };

    bool physical() const {
        return units_ == HostPixelUnits::physical;
    }

    PixelSize to_host(PixelSize logical, double scale) const {
        if (!converts(scale))
            return logical;
        if (agreed_ && agreed_->scale == scale && agreed_->logical == logical)
            return agreed_->host;
        return {round(logical.width * scale), round(logical.height * scale)};
    }

    PixelSize to_logical(PixelSize host, double scale) const {
        if (!converts(scale))
            return host;
        if (agreed_ && agreed_->scale == scale && agreed_->host == host)
            return agreed_->logical;
        return {round(host.width / scale), round(host.height / scale)};
    }

    /// Fit a size the host proposes, with `fit(width, height)` working in
    /// logical pixels and returning false when nothing fits. A size it takes as
    /// it is stays the host's own number of pixels.
    template <class Fit> bool fit(PixelSize& host, double scale, Fit&& fit) const {
        const auto proposed = to_logical(host, scale);
        auto fitted = proposed;
        if (!fit(fitted.width, fitted.height))
            return false;
        if (fitted != proposed)
            host = to_host(fitted, scale);
        return true;
    }

    /// Record that the host gave the editor a window of `host` pixels.
    void agree(PixelSize logical, PixelSize host, double scale) {
        agreed_ = Agreed{logical, host, scale};
        window_known_ = true;
        ++windows_;
    }

    /// Answer the host's question for the editor's size. The host makes its
    /// first window from this answer, so it is recorded until there is one. A
    /// later answer moves no window.
    PixelSize report(PixelSize logical, double scale) {
        const auto host = to_host(logical, scale);
        if (!window_known_)
            agreed_ = Agreed{logical, host, scale};
        return host;
    }

    /// Ask the host for a window of `logical` size with `ask(host_size)`, which
    /// returns false when the host refuses. The size is recorded first, because
    /// a host may set it from inside the call. A host may also release the
    /// editor there, and this record with it.
    template <class Ask> bool request(PixelSize logical, double scale, Ask&& ask) {
        const std::weak_ptr<const bool> alive = alive_;
        const auto agreed = agreed_;
        const auto window_known = window_known_;
        const auto windows = windows_;
        const auto host = to_host(logical, scale);
        agreed_ = Agreed{logical, host, scale};
        window_known_ = true;
        if (ask(host))
            return true;
        if (!alive.expired() && windows_ == windows) {
            agreed_ = agreed;
            window_known_ = window_known;
        }
        return false;
    }

    /// The host refused the pixels a new scale needs, so its window stays as it
    /// is: the logical size that fits it, or nothing when it already does.
    std::optional<PixelSize> fit_window(double scale) {
        if (!stale(scale))
            return std::nullopt;
        const auto window = agreed_->host;
        const auto logical = to_logical(window, scale);
        agree(logical, window, scale);
        return logical;
    }

    /// True when the host was told a size at another scale, so the pixels it
    /// holds for this editor are no longer right.
    bool stale(double scale) const {
        return physical() && agreed_ && agreed_->scale != scale;
    }

    /// The editor and its window are gone.
    void reset() {
        agreed_.reset();
        window_known_ = false;
        ++windows_; // a request still open restores nothing
    }

  private:
    bool converts(double scale) const {
        return physical() && scale > 0.0;
    }
    static std::uint32_t round(double pixels) {
        // A nonzero size never rounds away.
        return pixels <= 0.0 ? 0u : pixels < 1.0 ? 1u : static_cast<std::uint32_t>(pixels + 0.5);
    }

    HostPixelUnits units_ = host_pixel_units();
    std::optional<Agreed> agreed_;
    // Whether agreed_ is a window the host has, not only an answer to it.
    bool window_known_ = false;
    std::uint32_t windows_ = 0;
    // Expires with this record.
    std::shared_ptr<const bool> alive_ = std::make_shared<const bool>(true);
};

} // namespace pulp::format::detail
