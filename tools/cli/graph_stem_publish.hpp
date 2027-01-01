#pragma once

#include <cstddef>
#include <filesystem>
#include <system_error>
#include <utility>
#include <vector>

namespace pulp_cli::graph_detail {

struct GraphStemPublishResult {
    std::error_code error;
    std::size_t published_count = 0;
    std::filesystem::path failed_destination;
};

// A hard link publishes a staged WAV only when the destination is absent.
// Already published names are left alone on failure: another writer may have
// replaced one, so unlinking it would erase a file this invocation does not own.
template <typename AfterLink>
GraphStemPublishResult publish_staged_graph_wavs(
    const std::vector<std::pair<std::filesystem::path, std::filesystem::path>>& paths,
    AfterLink&& after_link) {
    for (std::size_t index = 0; index < paths.size(); ++index) {
        std::error_code error;
        std::filesystem::create_hard_link(paths[index].first, paths[index].second, error);
        if (error)
            return {error, index, paths[index].second};
        after_link(index);
    }
    return {{}, paths.size(), {}};
}

} // namespace pulp_cli::graph_detail
