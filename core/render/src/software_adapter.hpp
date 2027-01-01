#pragma once

#include <cstdint>

namespace pulp::render::detail {

/// True when an adapter runs on the CPU. Pass whether its type is CPU, and its
/// PCI vendor and device ids. The type alone is not enough: Windows' software
/// renderer (WARP, "Microsoft Basic Render Driver") calls itself an integrated
/// GPU.
constexpr bool is_software_adapter(bool type_is_cpu, std::uint32_t vendor_id,
                                   std::uint32_t device_id) {
    return type_is_cpu || (vendor_id == 0x1414 && device_id == 0x8c);
}

} // namespace pulp::render::detail
