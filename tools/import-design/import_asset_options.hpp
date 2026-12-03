#pragma once

// The DesignIR asset options pulp-import-design reads a design with. Kept in a
// header so a test can check what the importer passes: the asset base is always
// the absolute directory of the input file, never empty for a bare file name.

#include "document_asset_base.hpp"

#include <pulp/view/design_ir.hpp>

#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace pulp::import_design {

inline pulp::view::DesignIrAssetOptions
make_asset_options(const std::string& input_file, const std::string& input_url,
                   bool allow_network_fetch, int asset_timeout_ms,
                   const std::string& asset_cache_dir,
                   const std::unordered_map<std::string, std::string>& expected_asset_hashes,
                   const std::vector<std::filesystem::path>& extra_asset_roots = {}) {
    pulp::view::DesignIrAssetOptions asset_options;
    asset_options.allow_network_fetch = allow_network_fetch;
    asset_options.network_timeout_ms = asset_timeout_ms;
    if (!asset_cache_dir.empty())
        asset_options.cache_directory = asset_cache_dir;
    if (!input_url.empty())
        asset_options.base_url = input_url;
    if (!input_file.empty())
        asset_options.base_directory = document_asset_base(input_file);
    asset_options.expected_hash_by_uri = expected_asset_hashes;
    asset_options.extra_asset_roots = extra_asset_roots;
    return asset_options;
}

} // namespace pulp::import_design
