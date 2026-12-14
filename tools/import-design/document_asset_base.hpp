#pragma once

// The asset base directory for a DesignIR, import source or UI script read
// from `document`: the absolute directory that holds it.
//
// An empty base tells the asset reader to apply no containment, so a document
// could name any local path. `std::filesystem::path("ui.json").parent_path()`
// is empty, which is why every caller that starts from a user-supplied path
// goes through this instead of calling parent_path() itself. A bare file name
// resolves against the current directory, the directory it was read from.

#include <filesystem>
#include <system_error>

namespace pulp::import_design {

inline std::filesystem::path document_asset_base(const std::filesystem::path& document) {
    std::error_code ec;
    auto absolute = std::filesystem::absolute(document, ec);
    if (ec)
        return {};
    auto canonical = std::filesystem::weakly_canonical(absolute, ec);
    return (ec ? absolute.lexically_normal() : canonical).parent_path();
}

} // namespace pulp::import_design
