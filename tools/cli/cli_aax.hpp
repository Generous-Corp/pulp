// cli_aax.hpp — AAX SDK / validator discovery + setup-guidance helpers.
//
// The declarations for the AAX helper family (implemented across
// cli_common.cpp / cli_doctor_helpers.cpp). Used by `validate`, `doctor`, and
// `create`. Included by cli_common.hpp, so command files that already include
// that header need no change; include this directly when only the AAX helpers
// are needed.
#pragma once

#include <filesystem>
#include <string>

namespace fs = std::filesystem;

bool aax_supported_on_host();
std::string aax_download_url();
std::string aax_sdk_download_label();
std::string aax_validator_download_label();
bool looks_like_aax_sdk_root(const fs::path& path);
fs::path find_aax_sdk_root();
fs::path find_aax_validator_root();
fs::path aax_validator_commandline_dir(const fs::path& root);
void print_aax_setup_guidance(bool need_sdk, bool need_validator);

struct AaxValidatorResult {
    bool passed{false};
    int exit_code{-1};
    bool timed_out{false};
    std::string summary;
};

AaxValidatorResult run_aax_validator(const fs::path& validator_root, const fs::path& plugin_path,
                                     bool run_all, int timeout_ms = 120000);
bool aax_validator_result_passes(const std::string& json, int exit_code,
                                 const std::string& expected_test_id,
                                 const std::string& expected_plugin_path);
