#include <pulp/midi/sysex_dump.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
using pulp::midi::SysexDumpFrame;
using pulp::midi::SysexDumpView;

constexpr pulp::midi::SysexDumpLimits kLimits;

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

void invalid(std::string_view source, std::size_t offset, const char* reason) {
    if (!source.empty())
        std::cerr << source << ": ";
    std::cerr << "offset " << offset << ": " << reason << '\n';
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

std::optional<SysexDumpView> load_dump(const char* path, std::string_view source,
                                       std::vector<std::uint8_t>& bytes) {
    const auto input_error = [source](const char* reason) {
        if (!source.empty())
            std::cerr << source << ": ";
        std::cerr << reason << '\n';
    };

    std::error_code error;
    if (!fs::is_regular_file(path, error)) {
        input_error("input must be a readable regular file");
        return std::nullopt;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        input_error("could not open input");
        return std::nullopt;
    }

    std::array<char, 8192> chunk{};
    while (input.read(chunk.data(), chunk.size()) || input.gcount() != 0) {
        const auto count = static_cast<std::size_t>(input.gcount());
        if (count > kLimits.max_file_bytes - bytes.size()) {
            invalid(source, kLimits.max_file_bytes, "file exceeds byte limit");
            return std::nullopt;
        }
        bytes.insert(bytes.end(), chunk.data(), chunk.data() + count);
    }
    if (input.bad() || !input.eof()) {
        invalid(source, bytes.size(), "could not read input");
        return std::nullopt;
    }

    const auto dump = SysexDumpView::parse(bytes, kLimits);
    if (!dump) {
        invalid(source, dump.error().offset, describe_error(dump.error().code));
        return std::nullopt;
    }
    return dump.value();
}

bool finish_report() {
    if (std::cout.flush())
        return true;
    std::cerr << "could not write the report\n";
    return false;
}

int inspect(const char* path) {
    std::vector<std::uint8_t> bytes;
    const auto dump = load_dump(path, {}, bytes);
    if (!dump)
        return 1;

    constexpr char kHex[] = "0123456789ABCDEF";
    std::cout << "frame\toffset\tframe_bytes\tpayload_bytes\tsysex_id\n";
    std::size_t ordinal = 0;
    dump->for_each_frame([&](SysexDumpFrame bytes_frame) {
        const auto frame = describe_frame(bytes_frame.offset, bytes_frame.bytes);
        std::cout << ++ordinal << '\t' << frame.offset << '\t' << frame.bytes << '\t'
                  << frame.bytes - 2 << '\t';
        if (frame.id_digits == 0)
            std::cout << '-';
        for (unsigned digit = frame.id_digits; digit > 0; --digit)
            std::cout << kHex[(frame.id >> (4 * (digit - 1))) & 0xf];
        std::cout << '\n';
    });
    return finish_report() ? 0 : 1;
}

int compare(const char* left_path, const char* right_path) {
    std::vector<std::uint8_t> left_bytes;
    std::vector<std::uint8_t> right_bytes;
    const auto left = load_dump(left_path, "left", left_bytes);
    if (!left)
        return 1;
    const auto right = load_dump(right_path, "right", right_bytes);
    if (!right)
        return 1;

    std::vector<SysexDumpFrame> right_frames;
    right_frames.reserve(right->frame_count());
    right->for_each_frame([&](SysexDumpFrame frame) { right_frames.push_back(frame); });

    std::cout << "frame\tstatus\tleft_offset\tright_offset\tfirst_differing_byte\n";
    std::size_t index = 0;
    bool different = false;
    left->for_each_frame([&](SysexDumpFrame frame) {
        if (index >= right_frames.size()) {
            std::cout << index + 1 << "\tleft-only\t" << frame.offset << "\t-\t-\n";
            different = true;
        } else {
            const auto other = right_frames[index];
            const auto [left_byte, right_byte] = std::mismatch(
                frame.bytes.begin(), frame.bytes.end(), other.bytes.begin(), other.bytes.end());
            if (left_byte != frame.bytes.end() || right_byte != other.bytes.end()) {
                std::cout << index + 1 << "\tchanged\t" << frame.offset << '\t' << other.offset
                          << '\t' << left_byte - frame.bytes.begin() << '\n';
                different = true;
            }
        }
        ++index;
    });
    for (; index < right_frames.size(); ++index) {
        std::cout << index + 1 << "\tright-only\t-\t" << right_frames[index].offset << "\t-\n";
        different = true;
    }
    if (!finish_report())
        return 1;
    return different ? 3 : 0;
}

class ExtractionStage {
  public:
    ExtractionStage(fs::path directory, fs::path file)
        : directory_(std::move(directory)), file_(std::move(file)) {}

    ~ExtractionStage() {
        std::error_code error;
        fs::remove(file_, error);
        fs::remove(directory_, error);
    }

    ExtractionStage(const ExtractionStage&) = delete;
    ExtractionStage& operator=(const ExtractionStage&) = delete;

    const fs::path& file() const {
        return file_;
    }

  private:
    fs::path directory_;
    fs::path file_;
};

int write_frame(const fs::path& destination, std::span<const std::uint8_t> bytes) {
    std::random_device random;
    auto staging_directory =
        destination.parent_path() /
        (".pulp-sysex-" + std::to_string(random()) + "-" + std::to_string(random()));
    auto staged_file = staging_directory / "frame.syx";
    std::error_code error;
    if (!fs::create_directory(staging_directory, error)) {
        std::cerr << "could not create extraction staging directory\n";
        return 1;
    }
    const ExtractionStage stage(std::move(staging_directory), std::move(staged_file));

    std::ofstream output(stage.file(), std::ios::binary);
    if (output)
        output.write(reinterpret_cast<const char*>(bytes.data()),
                     static_cast<std::streamsize>(bytes.size()));
    output.close();
    if (!output) {
        std::cerr << "could not write the extracted frame\n";
        return 1;
    }

    // The destination becomes visible only after writing and closing the whole frame.
    fs::create_hard_link(stage.file(), destination, error);
    if (error) {
        std::cerr << "could not publish the extracted frame without replacing the destination\n";
        return 1;
    }
    return 0;
}

int extract(const char* input_path, std::size_t ordinal, const char* destination) {
    std::vector<std::uint8_t> bytes;
    const auto dump = load_dump(input_path, {}, bytes);
    if (!dump)
        return 1;
    if (ordinal > dump->frame_count()) {
        std::cerr << "frame " << ordinal << " is outside the dump (" << dump->frame_count()
                  << " frames)\n";
        return 1;
    }

    std::size_t index = 0;
    std::span<const std::uint8_t> selected;
    dump->for_each_frame([&](SysexDumpFrame frame) {
        if (++index == ordinal)
            selected = frame.bytes;
    });
    return write_frame(destination, selected);
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2)
            return inspect(argv[1]);
        if (argc == 4 && std::string_view(argv[1]) == "--compare")
            return compare(argv[2], argv[3]);
        if (argc == 5 && std::string_view(argv[1]) == "--extract") {
            const std::string_view argument(argv[3]);
            std::size_t ordinal = 0;
            const auto end = argument.data() + argument.size();
            const auto result = std::from_chars(argument.data(), end, ordinal);
            if (result.ec == std::errc{} && result.ptr == end && ordinal != 0)
                return extract(argv[2], ordinal, argv[4]);
            std::cerr << "frame must be a positive decimal number\n";
            return 2;
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cerr << "usage: pulp-sysex-inspect <dump.syx>\n"
                 "       pulp-sysex-inspect --compare <left.syx> <right.syx>\n"
                 "       pulp-sysex-inspect --extract <dump.syx> <frame> <output.syx>\n";
    return 2;
}
