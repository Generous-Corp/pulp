#include <catch2/catch_test_macros.hpp>

#include <fstream>
#include <string>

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
