#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pulp::cli {

using AudioCommandRunner = int (*)(const std::vector<std::string>& args);

struct AudioCommandRow {
    std::string_view name;
    std::string_view summary;
    AudioCommandRunner run;
    bool hidden;
};

std::span<const AudioCommandRow> audio_command_table() noexcept;

} // namespace pulp::cli
