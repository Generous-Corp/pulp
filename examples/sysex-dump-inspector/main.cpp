#include <pulp/midi/sysex_dump.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <system_error>
#include <vector>

namespace {

struct Frame {
    std::size_t offset;
    std::size_t bytes;
    std::uint32_t id;
    unsigned id_digits;
};

Frame describe_frame(std::size_t offset, std::span<const std::uint8_t> data) {
    Frame frame{offset, data.size(), 0, 0};
    if (data.size() < 3)
        return frame;
    if (data[1] != 0) {
        frame.id = data[1];
        frame.id_digits = 2;
    } else if (data.size() >= 5) {
        frame.id = (std::uint32_t{data[2]} << 8) | data[3];
        frame.id_digits = 6;
    }
    return frame;
}

int invalid(std::size_t offset, const char* reason) {
    std::cerr << "offset " << offset << ": " << reason << '\n';
    return 1;
}

const char* describe_error(pulp::midi::SysexDumpError code) {
    using enum pulp::midi::SysexDumpError;
    switch (code) {
    case kEmpty:
        return "file contains no SysEx frames";
    case kExpectedStart:
        return "expected SysEx start (F0)";
    case kUnexpectedStatus:
        return "expected a 7-bit payload byte or SysEx end (F7)";
    case kUnterminatedFrame:
        return "unexpected end of file inside SysEx frame";
    case kFileLimit:
        return "file exceeds byte limit";
    case kFrameLimit:
        return "SysEx frame exceeds byte limit";
    case kFrameCountLimit:
        return "too many SysEx frames";
    }
    return "invalid SysEx dump";
}

int inspect(std::istream& input) {
    constexpr pulp::midi::SysexDumpLimits kLimits;
    std::array<char, 8192> chunk{};
    std::vector<std::uint8_t> bytes;
    while (input.read(chunk.data(), chunk.size()) || input.gcount() != 0) {
        const auto count = static_cast<std::size_t>(input.gcount());
        if (count > kLimits.max_file_bytes - bytes.size())
            return invalid(kLimits.max_file_bytes, "file exceeds byte limit");
        bytes.insert(bytes.end(), chunk.data(), chunk.data() + count);
    }
    if (input.bad() || !input.eof())
        return invalid(bytes.size(), "could not read input");

    const auto dump = pulp::midi::SysexDumpView::parse(bytes, kLimits);
    if (!dump)
        return invalid(dump.error().offset, describe_error(dump.error().code));

    constexpr char kHex[] = "0123456789ABCDEF";
    std::cout << "frame\toffset\tframe_bytes\tpayload_bytes\tsysex_id\n";
    std::size_t ordinal = 0;
    dump.value().for_each_frame([&](pulp::midi::SysexDumpFrame bytes_frame) {
        const auto frame = describe_frame(bytes_frame.offset, bytes_frame.bytes);
        std::cout << ++ordinal << '\t' << frame.offset << '\t' << frame.bytes << '\t'
                  << frame.bytes - 2 << '\t';
        if (frame.id_digits == 0)
            std::cout << '-';
        for (unsigned digit = frame.id_digits; digit > 0; --digit)
            std::cout << kHex[(frame.id >> (4 * (digit - 1))) & 0xf];
        std::cout << '\n';
    });
    if (!std::cout.flush()) {
        std::cerr << "could not write the report\n";
        return 1;
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: pulp-sysex-inspect <dump.syx>\n";
        return 2;
    }

    std::error_code error;
    if (!std::filesystem::is_regular_file(argv[1], error)) {
        std::cerr << "input must be a readable regular file\n";
        return 1;
    }
    std::ifstream input(argv[1], std::ios::binary);
    if (!input) {
        std::cerr << "could not open input\n";
        return 1;
    }
    return inspect(input);
}
