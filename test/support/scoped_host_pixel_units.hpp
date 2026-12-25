#pragma once

#include <pulp/format/detail/host_pixels.hpp>

#include <optional>

namespace pulp::test_support {

/// Makes adapters opened inside the scope treat host sizes as `units`, so the
/// Windows and X11 rule runs on every platform.
class ScopedHostPixelUnits {
  public:
    explicit ScopedHostPixelUnits(format::detail::HostPixelUnits units)
        : before_(format::detail::host_pixel_units_for_testing()) {
        format::detail::host_pixel_units_for_testing() = units;
    }
    ~ScopedHostPixelUnits() {
        format::detail::host_pixel_units_for_testing() = before_;
    }
    ScopedHostPixelUnits(const ScopedHostPixelUnits&) = delete;
    ScopedHostPixelUnits& operator=(const ScopedHostPixelUnits&) = delete;

  private:
    std::optional<format::detail::HostPixelUnits> before_;
};

} // namespace pulp::test_support
