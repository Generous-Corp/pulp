#include <catch2/catch_test_macros.hpp>

#include <pulp/platform/child_process.hpp>

#include "tools/cli/audio/audio_command_table.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

int cmd_audio_validate(const std::vector<std::string>&) {
    return 0;
}
int cmd_audio_render(const std::vector<std::string>& args) {
    return args == std::vector<std::string>{"--help"} ? 23 : 91;
}
int cmd_audio_render_worker(const std::vector<std::string>&) {
    return 0;
}
int cmd_audio_plugin_inspect(const std::vector<std::string>&) {
    return 0;
}
int cmd_audio_plugin_inspect_worker(const std::vector<std::string>&) {
    return 0;
}
int cmd_audio_scope_dispatch(const std::vector<std::string>&) {
    return 0;
}
int cmd_audio_compare(const std::vector<std::string>&) {
    return 0;
}
int cmd_audio_formats(const std::vector<std::string>&) {
    return 0;
}
int cmd_audio_sampler_mip(const std::vector<std::string>&) {
    return 0;
}
int cmd_audio_spectrogram(const std::vector<std::string>&) {
    return 0;
}
int cmd_audio_waveform(const std::vector<std::string>&) {
    return 0;
}
int cmd_audio_inspect(const std::vector<std::string>&) {
    return 0;
}
int cmd_audio_heritage(const std::vector<std::string>&) {
    return 0;
}

namespace {

struct AudioInvocation {
    const char* label;
    std::vector<std::string> args;
};

std::vector<AudioInvocation> audio_invocations() {
    return {
        {"validate", {"audio", "validate"}},
        {"render", {"audio", "render", "--help"}},
        {"plugin-inspect", {"audio", "plugin-inspect", "--help"}},
        {"scope", {"audio", "scope", "--help"}},
        {"compare", {"audio", "compare", "--help"}},
        {"formats", {"audio", "formats", "--help"}},
        {"sampler-mip", {"audio", "sampler-mip", "--help"}},
        {"spectrogram", {"audio", "spectrogram", "--help"}},
        {"waveform", {"audio", "waveform", "--help"}},
        {"inspect", {"audio", "inspect", "--help"}},
        {"heritage", {"audio", "heritage", "validate"}},
        {"model", {"audio", "model"}},
        {"excerpt-find", {"audio", "excerpt-find"}},
        {"read-bundle", {"audio", "read-bundle"}},
        {"unknown", {"audio", "__a1_unknown_command__"}},
    };
}

} // namespace

TEST_CASE("audio table dispatches known rows and rejects unknown names", "[cli][audio]") {
    const auto table = pulp::cli::audio_command_table();
    const auto known = std::find_if(table.begin(), table.end(),
                                    [](const auto& row) { return row.name == "render"; });
    REQUIRE(known != table.end());
    REQUIRE(known->run != nullptr);
    CHECK(known->run({"--help"}) == 23);

    const auto unknown = std::find_if(table.begin(), table.end(), [](const auto& row) {
        return row.name == "__a1_unknown_command__";
    });
    CHECK(unknown == table.end());
}

TEST_CASE("audio command table has one runnable row per indexed command", "[cli][audio]") {
    const auto path = std::string(PULP_SOURCE_DIR) + "/tools/cli/audio/audio_command_table.cpp";
    std::ifstream source(path);
    REQUIRE(source.good());
    const std::string text((std::istreambuf_iterator<char>(source)), {});
    for (const auto* name : {"validate", "render", "plugin-inspect", "scope", "compare", "formats",
                             "sampler-mip", "spectrogram", "waveform", "inspect", "heritage"}) {
        CHECK(text.find(std::string("{\"") + name + "\"") != std::string::npos);
    }
    CHECK(text.find("run = nullptr") == std::string::npos);
    CHECK(text.find("cmd_audio_scope_dispatch") != std::string::npos);
}

TEST_CASE("audio dispatch preserves base stdout stderr and exit codes", "[cli][audio][parity]") {
#if !defined(PULP_CLI_BINARY)
    SKIP("candidate CLI binary is not configured");
#else
    const char* base_env = std::getenv("PULP_AUDIO_BASE_CLI");
    if (base_env == nullptr || *base_env == '\0')
        SKIP("set PULP_AUDIO_BASE_CLI to the pre-refactor executable for the parity receipt");

    const std::filesystem::path base(base_env);
    const std::filesystem::path candidate(PULP_CLI_BINARY);
    REQUIRE(std::filesystem::is_regular_file(base));
    REQUIRE(std::filesystem::is_regular_file(candidate));
    const auto base_path = std::filesystem::canonical(base);
    const auto candidate_path = std::filesystem::canonical(candidate);
    REQUIRE(base_path != candidate_path);
    const auto base_size = std::filesystem::file_size(base_path);
    const auto candidate_size = std::filesystem::file_size(candidate_path);
    REQUIRE(base_size > 0);
    REQUIRE(candidate_size > 0);
    if (base_size == candidate_size) {
        std::ifstream base_bytes(base_path, std::ios::binary);
        std::ifstream candidate_bytes(candidate_path, std::ios::binary);
        REQUIRE(base_bytes.good());
        REQUIRE(candidate_bytes.good());
        REQUIRE_FALSE(std::equal(
            std::istreambuf_iterator<char>(base_bytes), std::istreambuf_iterator<char>(),
            std::istreambuf_iterator<char>(candidate_bytes), std::istreambuf_iterator<char>()));
    }

    const auto working_directory = std::filesystem::current_path();
    for (const auto& invocation : audio_invocations()) {
        INFO("audio verb: " << invocation.label);
        REQUIRE(std::filesystem::current_path() == working_directory);
        const auto before = pulp::platform::exec(base_path.string(), invocation.args, 30000);
        const auto after = pulp::platform::exec(candidate_path.string(), invocation.args, 30000);
        REQUIRE_FALSE(before.timed_out);
        REQUIRE_FALSE(after.timed_out);
        REQUIRE_FALSE(before.was_cancelled);
        REQUIRE_FALSE(after.was_cancelled);
        REQUIRE_FALSE(before.output_limit_exceeded);
        REQUIRE_FALSE(after.output_limit_exceeded);
        REQUIRE(before.exit_code >= 0);
        REQUIRE(after.exit_code >= 0);
        CHECK(before.exit_code == after.exit_code);
        CHECK(before.stdout_output == after.stdout_output);
        CHECK(before.stderr_output == after.stderr_output);
    }
#endif
}
