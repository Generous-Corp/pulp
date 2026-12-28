#pragma once

#include <cstdint>
#include <string>

namespace pulp::test {

inline std::string vellum_provider_macho(std::uint32_t reexport_command = 0x8000001f) {
    constexpr char provider[] = "@rpath/libvellum-skia-dawn-provider-d7578929598a.dylib";
    constexpr std::uint32_t command_bytes = (24 + sizeof(provider) + 7) & ~7u;
    const std::uint32_t words[] = {
        0xfeedfacf,    0x0100000c, 0, 6, 1, command_bytes, 0, 0, reexport_command,
        command_bytes, 24,         0, 0, 0,
    };
    std::string bytes;
    for (auto word : words) {
        for (int shift = 0; shift < 32; shift += 8)
            bytes.push_back(static_cast<char>(word >> shift));
    }
    bytes.append(provider, sizeof(provider));
    bytes.resize(32 + command_bytes, '\0');
    return bytes;
}

} // namespace pulp::test
