#pragma once

#include <filesystem>
#include <vector>

namespace pulp::cli {

// Moves everything in `from` into the existing directory `to`. An entry that
// cannot be renamed, because `to` already has a directory of that name or a
// virus scanner still holds a file, is copied over what is there. Copying the
// SDK's thousands of files writes them all a second time, which takes minutes on
// Windows. Throws std::filesystem::filesystem_error when neither works.
inline void move_directory_contents(const std::filesystem::path& from,
                                    const std::filesystem::path& to) {
    namespace fs = std::filesystem;
    std::vector<fs::path> entries;
    for (const auto& entry : fs::directory_iterator(from))
        entries.push_back(entry.path());
    for (const auto& path : entries) {
        const auto target = to / path.filename();
        std::error_code failed;
        fs::rename(path, target, failed);
        if (failed)
            fs::copy(path, target,
                     fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    }
}

} // namespace pulp::cli
