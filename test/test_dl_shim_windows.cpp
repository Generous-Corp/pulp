// SPDX-License-Identifier: MIT
//
// How the hosts load a plug-in library on Windows.

#include <pulp/host/dl_shim.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>
#include <system_error>

namespace {

int answer_of(const std::string& path) {
    void* library = dlopen(path.c_str(), RTLD_NOW);
    if (!library)
        return 0;
    auto* answer = reinterpret_cast<int (*)()>(dlsym(library, "pulp_dl_shim_fixture_answer"));
    const int value = answer ? answer() : 0;
    dlclose(library);
    return value;
}

} // namespace

TEST_CASE("a plug-in finds the libraries that lie beside it", "[host][dl-shim]") {
    const std::filesystem::path plugin = PULP_DL_SHIM_FIXTURE_DEPENDENT_PATH;
    REQUIRE(std::filesystem::is_regular_file(plugin));
    // The directory of this program is searched too, so it must not have them.
    wchar_t program[32768]{};
    REQUIRE(::GetModuleFileNameW(nullptr, program, 32768) != 0);
    REQUIRE(std::filesystem::path(program).parent_path() != plugin.parent_path());
    REQUIRE(::SetThreadErrorMode(SEM_FAILCRITICALERRORS, nullptr) != FALSE); // no message box
    REQUIRE(::LoadLibraryW(plugin.c_str()) == nullptr);

    CHECK(answer_of(plugin.string()) == 42);
    CHECK(answer_of(plugin.generic_string()) == 42);
}

TEST_CASE("a plug-in by a relative path still loads", "[host][dl-shim]") {
    std::error_code ec;
    const auto relative = std::filesystem::relative(PULP_DL_SHIM_FIXTURE_LEAF_PATH, ec);
    if (relative.empty())
        SKIP("the build is on another drive");
    void* library = dlopen(relative.string().c_str(), RTLD_NOW);
    CHECK(library != nullptr);
    if (library)
        CHECK(dlclose(library) == 0);
}

TEST_CASE("a missing plug-in is refused", "[host][dl-shim]") {
    CHECK(dlopen("C:\\no-such-folder\\no-such-plugin.clap", RTLD_NOW) == nullptr);
    CHECK(dlopen("", RTLD_NOW) == nullptr);
}
