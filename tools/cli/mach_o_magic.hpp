#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>

namespace pulp::cli {

// True when the file starts with a Mach-O or universal binary magic number.
inline bool is_macho_file(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::array<unsigned char, 4> b{};
    if (!in.read(reinterpret_cast<char*>(b.data()), b.size()))
        return false;
    const std::uint32_t big = (std::uint32_t{b[0]} << 24) | (std::uint32_t{b[1]} << 16) |
                              (std::uint32_t{b[2]} << 8) | std::uint32_t{b[3]};
    switch (big) {
    case 0xfeedfaceu:
    case 0xfeedfacfu: // big-endian thin
    case 0xcefaedfeu:
    case 0xcffaedfeu: // little-endian thin, as read big-endian
    case 0xcafebabeu:
    case 0xbebafecau:
    case 0xbfbafecau:
    case 0xcafebabfu: // universal
        return true;
    default:
        return false;
    }
}

} // namespace pulp::cli
