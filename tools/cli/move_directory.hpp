#pragma once

#include <filesystem>
#include <vector>

namespace pulp::cli {

// Moves everything in `from` into the existing directory `to`. An entry that
// cannot be renamed, because `to` already has a directory of that name or a
// virus scanner still holds a file, is copied over what is there. Copying the
// SDK's thousands of files writes them all a second time, which takes minutes on
// Windows. Cleanup of a copied source is best effort: a reader can keep it
// undeletable on Windows, and the caller's staging cleanup will retry it.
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
        if (failed) {
            if (fs::is_directory(path)) {
                // Copy the directory's children into an existing target. Passing
                // the directory itself to fs::copy would create target/<name>.
                if (fs::exists(target) && !fs::is_directory(target))
                    fs::remove_all(target);
                fs::create_directories(target);
                for (const auto& child : fs::directory_iterator(path))
                    fs::copy(child.path(), target / child.path().filename(),
                             fs::copy_options::recursive | fs::copy_options::overwrite_existing);
            } else {
                if (fs::exists(target) && fs::is_directory(target))
                    fs::remove_all(target);
                fs::copy_file(path, target, fs::copy_options::overwrite_existing);
            }
            std::error_code cleanup_error;
            fs::remove_all(path, cleanup_error);
        }
    }
}

} // namespace pulp::cli
