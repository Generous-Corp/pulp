#include "support/unique_temp_dir.hpp"
#include "tools/cli/local_sdk_profile.hpp"
#include "tools/cli/ship_tracing_guard.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <optional>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace local_sdk = pulp::cli::local_sdk;
namespace fs = std::filesystem;

namespace {

struct TempDir {
    fs::path path;
    TempDir() {
        path = pulp::test::make_unique_temp_dir("pulp-local-sdk-profile");
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void write_file(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    REQUIRE(out);
    out << text;
    REQUIRE(out.good());
}

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

local_sdk::Identity identity(std::string sha = std::string(40, 'a')) {
    return {
        .sdk_version = "1.2.3",
        .source_git_sha = std::move(sha),
        .platform = "darwin-arm64",
        .cmake_version = "cmake version 4.1.0",
        .generator = "Ninja",
        .compiler = "Apple clang version 17.0.0",
        .macos_sdk = "26.0",
        .deployment_target = "13.4",
        .skia_identity = "chrome/m152",
        .vst3_git_sha = std::string(40, 'b'),
        .ausdk_git_sha = std::string(40, 'c'),
    };
}

void plant_install(const fs::path& prefix, const fs::path& build,
                   const local_sdk::Identity& expected) {
    write_file(prefix / "version.txt", expected.sdk_version + "\n");
    write_file(prefix / "sdk_build_type.txt", "Release\n");
    write_file(prefix / "lib/cmake/Pulp/PulpConfig.cmake", "# config\n");
    write_file(
        prefix / "lib/cmake/Pulp/PulpTargets.cmake",
        "Pulp::format Pulp::standalone Pulp::render Pulp::clap Pulp::vst3-sdk Pulp::ausdk\n");
    write_file(prefix / "include/pulp/runtime/build_info.hpp",
               "kBuildType   = \"Release\";\n"
               "kGitSha      = \"" +
                   expected.source_git_sha.substr(0, 7) +
                   "\";\n"
                   "kGitDirty                = false;\n");
    write_file(build / "CMakeCache.txt", "CMAKE_BUILD_TYPE:STRING=Release\n"
                                         "CMAKE_OSX_ARCHITECTURES:STRING=arm64\n"
                                         "CMAKE_OSX_DEPLOYMENT_TARGET:STRING=13.4\n"
                                         "SKIA_DIR:PATH=/source/external/skia-build\n"
                                         "PULP_ENABLE_GPU:BOOL=ON\n"
                                         "PULP_HAS_SKIA:INTERNAL=TRUE\n"
                                         "PULP_ENABLE_DESIGN_IMPORT:BOOL=ON\n"
                                         "PULP_BUILD_WEBVIEW:BOOL=ON\n"
                                         "PULP_HAS_VST3:INTERNAL=TRUE\n"
                                         "PULP_HAS_AUSDK:INTERNAL=TRUE\n"
                                         "PULP_HAS_CLAP:INTERNAL=TRUE\n"
                                         "PULP_ENABLE_AUDIO_PROBES:BOOL=OFF\n"
                                         "PULP_ENABLE_INSPECTOR:BOOL=OFF\n"
                                         "PULP_DEV_BRIDGE_EXEC:BOOL=OFF\n"
                                         "PULP_PROFILE:STRING=dev\n");
}

} // namespace

TEST_CASE("forge development SDK paths are immutable per source and toolchain",
          "[cli][sdk][forge-dev]") {
    const auto first = identity();
    auto second = first;
    second.source_git_sha = std::string(40, 'd');
    auto toolchain_change = first;
    toolchain_change.compiler = "Apple clang version 18.0.0";

    const auto a = local_sdk::profile_paths("/tmp/pulp-home", first);
    const auto b = local_sdk::profile_paths("/tmp/pulp-home", second);
    const auto c = local_sdk::profile_paths("/tmp/pulp-home", toolchain_change);

    REQUIRE(a.install_prefix != b.install_prefix);
    REQUIRE(a.install_prefix != c.install_prefix);
    REQUIRE(a.install_prefix.string().find(first.source_git_sha) != std::string::npos);
    REQUIRE(a.install_prefix.string().find("sdk-dev/forge-v1/darwin-arm64") != std::string::npos);
    REQUIRE(a.input_fingerprint.size() == 12);
}

TEST_CASE("forge development SDK install arguments fail closed", "[cli][sdk][forge-dev]") {
    const auto valid = local_sdk::parse_install_arguments(
        {"--local", "--profile", "forge-dev", "--print-path"}, "1.0.0");
    REQUIRE(valid.ok);
    REQUIRE(valid.from_local);
    REQUIRE(valid.print_path);
    REQUIRE(valid.profile == "forge-dev");
    REQUIRE(valid.version == "1.0.0");

    REQUIRE_FALSE(local_sdk::parse_install_arguments({"--profile", "forge-dev"}, "1.0.0").ok);
    REQUIRE_FALSE(local_sdk::parse_install_arguments({"--local", "--print-path"}, "1.0.0").ok);
    REQUIRE_FALSE(
        local_sdk::parse_install_arguments({"--local", "--profile", "release"}, "1.0.0").ok);
    REQUIRE_FALSE(local_sdk::parse_install_arguments({"--local", "--profile"}, "1.0.0").ok);
    REQUIRE_FALSE(local_sdk::parse_install_arguments({"--local", "--unknown"}, "1.0.0").ok);
    REQUIRE_FALSE(local_sdk::parse_install_arguments(
                      {"--local", "--profile", "forge-dev", "--version", "1.0.0"}, "1.0.0")
                      .ok);
}

TEST_CASE("development SDK preserves locked provider archives and thins owned archives",
          "[cli][sdk][forge-dev]") {
    using Action = local_sdk::ArchiveSliceAction;
    const auto action = [](const fs::path& path, const std::string& archs) {
        return local_sdk::archive_slice_action(path, archs);
    };
    REQUIRE(action("external/skia-build/build/mac-gpu/lib/Release/libdawn_combined.a",
                   "x86_64 arm64") == Action::Keep);
    REQUIRE(action("external/skia-build/build/mac-gpu/lib/Release/libskia.a", "arm64 x86_64") ==
            Action::Keep);
    REQUIRE(action("external/skia-build/build/mac-gpu/lib/Release/libdawn_combined.a", "x86_64") ==
            Action::Reject);
    REQUIRE(action("external/skia-build/build/mac-gpu/lib/Release/libdawn_combined.a", "") ==
            Action::Reject);
    REQUIRE(action("lib/libpulp-runtime.a", "x86_64 arm64") == Action::ThinToArm64);
    REQUIRE(action("lib/libpulp-runtime.a", "arm64") == Action::Keep);
    REQUIRE(action("lib/libpulp-runtime.a", "x86_64") == Action::Reject);
    // Only this installed provider subtree is locked; similar names remain owned.
    REQUIRE(action("external/skia-build-copy/libskia.a", "arm64 x86_64") == Action::ThinToArm64);
    REQUIRE(action("lib/libdawn_combined.a", "arm64 x86_64") == Action::ThinToArm64);
}

TEST_CASE("forge development SDK configure profile pins required capabilities",
          "[cli][sdk][forge-dev]") {
    const auto args = local_sdk::configure_arguments("/source with spaces", "/build with spaces",
                                                     "/stage with spaces", identity(),
                                                     std::nullopt);
    const auto contains = [&](const std::string& value) {
        return std::find(args.begin(), args.end(), value) != args.end();
    };

    REQUIRE(contains("-DCMAKE_BUILD_TYPE=Release"));
    REQUIRE(contains("-DCMAKE_C_COMPILER=/usr/bin/clang"));
    REQUIRE(contains("-DCMAKE_CXX_COMPILER=/usr/bin/clang++"));
    REQUIRE(contains("-DPULP_MACOS_ARCH=arm64"));
    REQUIRE(contains("-DPULP_ENABLE_GPU=ON"));
    REQUIRE(contains("-DPULP_REQUIRE_GPU_FOR_SDK=ON"));
    REQUIRE(contains("-DPULP_ENABLE_DESIGN_IMPORT=ON"));
    REQUIRE(contains("-DPULP_BUILD_WEBVIEW=ON"));
    REQUIRE(contains("-DPULP_ENABLE_AUDIO_PROBES=OFF"));
    REQUIRE(contains("-DPULP_ENABLE_INSPECTOR=OFF"));
    REQUIRE(contains("-DPULP_DEV_BRIDGE_EXEC=OFF"));
    REQUIRE(contains("-DPULP_BUILD_TESTS=OFF"));
    REQUIRE(contains("-DPULP_BUILD_EXAMPLES=OFF"));
    // A development SDK: design import and the GPU stay on, so it is pinned to
    // the dev profile explicitly rather than inheriting whatever the cache held.
    REQUIRE(contains("-DPULP_PROFILE=dev"));
    REQUIRE_FALSE(contains("-DPULP_PROFILE=release"));
    REQUIRE(contains("-DCMAKE_INSTALL_PREFIX=/stage with spaces"));
    REQUIRE(contains("-DCMAKE_OSX_DEPLOYMENT_TARGET=13.4"));
    REQUIRE(contains("-DSKIA_DIR=/source with spaces/external/skia-build"));

    // Design import is ON above, so the browser-capture scripts are installed.
    // Without a Node runtime staged beside them they have no interpreter, and a
    // Forge configure against the resulting SDK fails on the missing payload
    // rather than degrading — so the flag has to reach CMake whenever a runtime
    // was resolved, and must be absent when one was not.
    const auto has_node_flag = [&] {
        return std::any_of(args.begin(), args.end(), [](const std::string& value) {
            return value.rfind("-DPULP_NODE_RUNTIME_EXECUTABLE=", 0) == 0;
        });
    };
    REQUIRE_FALSE(has_node_flag());

    const auto staged = local_sdk::configure_arguments("/source with spaces", "/build with spaces",
                                                       "/stage with spaces", identity(),
                                                       std::filesystem::path("/node with spaces/node"));
    REQUIRE(std::find(staged.begin(), staged.end(),
                      "-DPULP_NODE_RUNTIME_EXECUTABLE=/node with spaces/node") != staged.end());
}

TEST_CASE("forge development SDK validation accepts only the complete arm64 profile",
          "[cli][sdk][forge-dev]") {
    TempDir tmp;
    const auto expected = identity();
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, expected);

    auto validation = local_sdk::validate_staged_install(
        prefix, build, expected, "/source/external/skia-build");
    REQUIRE(validation.ok);
    REQUIRE(validation.errors.empty());

    write_file(build / "CMakeCache.txt", "CMAKE_BUILD_TYPE:STRING=Debug\n"
                                         "CMAKE_OSX_ARCHITECTURES:STRING=x86_64\n");
    validation = local_sdk::validate_staged_install(
        prefix, build, expected, "/source/external/skia-build");
    REQUIRE_FALSE(validation.ok);
    REQUIRE(validation.errors.size() >= 6);
}

TEST_CASE("forge development SDK validation rejects missing format and GPU targets",
          "[cli][sdk][forge-dev]") {
    TempDir tmp;
    const auto expected = identity();
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, expected);
    write_file(prefix / "lib/cmake/Pulp/PulpTargets.cmake", "Pulp::format Pulp::clap\n");

    const auto validation = local_sdk::validate_staged_install(
        prefix, build, expected, "/source/external/skia-build");
    REQUIRE_FALSE(validation.ok);
    REQUIRE(validation.errors.size() == 4);
}

TEST_CASE("forge development SDK validation rejects environment-selected build inputs",
          "[cli][sdk][forge-dev]") {
    TempDir tmp;
    const auto expected = identity();
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, expected);
    auto cache = local_sdk::parse_cmake_cache(build / "CMakeCache.txt");
    REQUIRE(cache.at("SKIA_DIR") == "/source/external/skia-build");

    write_file(build / "CMakeCache.txt", "CMAKE_BUILD_TYPE:STRING=Release\n"
                                         "CMAKE_OSX_ARCHITECTURES:STRING=arm64\n"
                                         "CMAKE_OSX_DEPLOYMENT_TARGET:STRING=15.0\n"
                                         "SKIA_DIR:PATH=/tmp/unpinned-skia\n"
                                         "PULP_ENABLE_GPU:BOOL=ON\n"
                                         "PULP_HAS_SKIA:INTERNAL=TRUE\n"
                                         "PULP_ENABLE_DESIGN_IMPORT:BOOL=ON\n"
                                         "PULP_BUILD_WEBVIEW:BOOL=ON\n"
                                         "PULP_HAS_VST3:INTERNAL=TRUE\n"
                                         "PULP_HAS_AUSDK:INTERNAL=TRUE\n"
                                         "PULP_HAS_CLAP:INTERNAL=TRUE\n"
                                         "PULP_ENABLE_AUDIO_PROBES:BOOL=OFF\n"
                                         "PULP_ENABLE_INSPECTOR:BOOL=OFF\n");
    const auto validation = local_sdk::validate_staged_install(
        prefix, build, expected, "/source/external/skia-build");
    REQUIRE_FALSE(validation.ok);
    REQUIRE(std::find(validation.errors.begin(), validation.errors.end(),
                      "configured macOS deployment target does not match the immutable profile") !=
            validation.errors.end());
    REQUIRE(std::find(validation.errors.begin(), validation.errors.end(),
                      "configured Skia directory does not match the immutable profile") !=
            validation.errors.end());
}

TEST_CASE("forge development SDK provenance is explicitly non-distributable",
          "[cli][sdk][forge-dev]") {
    TempDir tmp;
    const auto expected = identity();
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, expected);
    const auto fingerprint = local_sdk::input_fingerprint(expected);
    const auto json = local_sdk::serialize_provenance(expected, fingerprint);

    REQUIRE(json.find("\"kind\": \"development\"") != std::string::npos);
    REQUIRE(json.find("\"profile\": \"forge-dev\"") != std::string::npos);
    REQUIRE(json.find("\"distribution_eligible\": false") != std::string::npos);
    REQUIRE(json.find("\"source_git_dirty\": false") != std::string::npos);
    REQUIRE(json.find("\"architectures\": [\"arm64\"]") != std::string::npos);
    REQUIRE(json.find("\"webview\": true") != std::string::npos);
    REQUIRE(json.find("\"bridge_exec\": false") != std::string::npos);
    REQUIRE(json.find("\"build_profile\": \"dev\"") != std::string::npos);
    REQUIRE(json.find(tmp.path.string()) == std::string::npos);

    std::string error;
    REQUIRE(local_sdk::write_file_atomically(prefix / "sdk-provenance.json", json, error));
    REQUIRE(error.empty());
    REQUIRE(local_sdk::validate_published_install(prefix, expected).ok);
}

TEST_CASE("forge development SDK validation rejects a shell exec bridge in the archive",
          "[cli][sdk][forge-dev]") {
    TempDir tmp;
    const auto expected = identity();
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, expected);
    const auto bridge_error = [](const local_sdk::Validation& v) {
        return std::find_if(v.errors.begin(), v.errors.end(), [](const std::string& e) {
                   return e.find("shell exec/execAsync JS bridge") != std::string::npos;
               }) != v.errors.end();
    };

    // Control: the planted cache says OFF, so nothing below fails for another reason.
    REQUIRE(
        local_sdk::validate_staged_install(prefix, build, expected, "/source/external/skia-build")
            .ok);

    auto cache = read_file(build / "CMakeCache.txt");
    const auto off = cache.find("PULP_DEV_BRIDGE_EXEC:BOOL=OFF\n");
    REQUIRE(off != std::string::npos);

    // ON: the archive would carry exec/execAsync while provenance promises it does not.
    auto on = cache;
    on.replace(off, std::string("PULP_DEV_BRIDGE_EXEC:BOOL=OFF\n").size(),
               "PULP_DEV_BRIDGE_EXEC:BOOL=ON\n");
    write_file(build / "CMakeCache.txt", on);
    REQUIRE(bridge_error(local_sdk::validate_staged_install(prefix, build, expected,
                                                            "/source/external/skia-build")));

    // Absent: a source tree that predates the option compiled the bridge in
    // unconditionally, so a missing key is not evidence of absence.
    auto absent = cache;
    absent.erase(off, std::string("PULP_DEV_BRIDGE_EXEC:BOOL=OFF\n").size());
    write_file(build / "CMakeCache.txt", absent);
    REQUIRE(bridge_error(local_sdk::validate_staged_install(prefix, build, expected,
                                                            "/source/external/skia-build")));
}

TEST_CASE("forge development SDK validation requires the dev build profile in the cache",
          "[cli][sdk][forge-dev]") {
    TempDir tmp;
    const auto expected = identity();
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, expected);
    const auto profile_error = [](const local_sdk::Validation& v) {
        return std::find_if(v.errors.begin(), v.errors.end(), [](const std::string& e) {
                   return e.find("PULP_PROFILE=dev") != std::string::npos;
               }) != v.errors.end();
    };

    // Control: the planted cache says dev, so nothing below fails for another reason.
    REQUIRE(
        local_sdk::validate_staged_install(prefix, build, expected, "/source/external/skia-build")
            .ok);

    auto cache = read_file(build / "CMakeCache.txt");
    const auto dev = cache.find("PULP_PROFILE:STRING=dev\n");
    REQUIRE(dev != std::string::npos);

    // release: the provenance would say dev while the configure was held to the
    // release set, which is a different SDK.
    auto release = cache;
    release.replace(dev, std::string("PULP_PROFILE:STRING=dev\n").size(),
                    "PULP_PROFILE:STRING=release\n");
    write_file(build / "CMakeCache.txt", release);
    REQUIRE(profile_error(local_sdk::validate_staged_install(prefix, build, expected,
                                                             "/source/external/skia-build")));

    // Absent: a source tree that predates PULP_PROFILE, so the recorded profile
    // would be a claim the configure never made.
    auto absent = cache;
    absent.erase(dev, std::string("PULP_PROFILE:STRING=dev\n").size());
    write_file(build / "CMakeCache.txt", absent);
    REQUIRE(profile_error(local_sdk::validate_staged_install(prefix, build, expected,
                                                             "/source/external/skia-build")));
}

TEST_CASE("forge development SDK provenance rejects a different source commit",
          "[cli][sdk][forge-dev]") {
    TempDir tmp;
    const auto expected = identity();
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, expected);
    std::string error;
    REQUIRE(local_sdk::write_file_atomically(
        prefix / "sdk-provenance.json",
        local_sdk::serialize_provenance(expected, local_sdk::input_fingerprint(expected)), error));

    auto other = expected;
    other.source_git_sha = std::string(40, 'e');
    const auto validation = local_sdk::validate_published_install(prefix, other);
    REQUIRE_FALSE(validation.ok);
}

namespace {

local_sdk::Identity trace_identity() {
    auto i = identity();
    i.profile = local_sdk::Profile::trace;
    return i;
}

// Upgrade a release-shaped planted install into a traced one: the CMake cache
// says tracing was on, the exported package declares the tracing target, and
// the runtime archive carries the retained ship sentinel that
// `core/runtime/src/trace.cpp` emits only under PULP_TRACING.
void plant_tracing_evidence(const fs::path& prefix, const fs::path& build) {
    auto cache = std::string("CMAKE_BUILD_TYPE:STRING=Release\n"
                             "CMAKE_OSX_ARCHITECTURES:STRING=arm64\n"
                             "CMAKE_OSX_DEPLOYMENT_TARGET:STRING=13.4\n"
                             "SKIA_DIR:PATH=/source/external/skia-build\n"
                             "PULP_ENABLE_GPU:BOOL=ON\n"
                             "PULP_HAS_SKIA:INTERNAL=TRUE\n"
                             "PULP_ENABLE_DESIGN_IMPORT:BOOL=ON\n"
                             "PULP_BUILD_WEBVIEW:BOOL=ON\n"
                             "PULP_HAS_VST3:INTERNAL=TRUE\n"
                             "PULP_HAS_AUSDK:INTERNAL=TRUE\n"
                             "PULP_HAS_CLAP:INTERNAL=TRUE\n"
                             "PULP_ENABLE_AUDIO_PROBES:BOOL=OFF\n"
                             "PULP_ENABLE_INSPECTOR:BOOL=OFF\n"
                             "PULP_DEV_BRIDGE_EXEC:BOOL=OFF\n"
                             "PULP_PROFILE:STRING=dev\n"
                             "PULP_TRACING:BOOL=ON\n");
    write_file(build / "CMakeCache.txt", cache);
    write_file(prefix / "lib/cmake/Pulp/PulpTargets.cmake",
               "Pulp::format Pulp::standalone Pulp::render Pulp::clap Pulp::vst3-sdk "
               "Pulp::ausdk Pulp::tracing\n");
    write_file(prefix / "lib/libpulp-runtime.a",
               std::string("\x21<arch>\npadding") + std::string(pulp::cli::kTracingShipSentinel) +
                   "more padding");
}

} // namespace

TEST_CASE("trace SDK install arguments parse beside forge-dev", "[cli][sdk][trace]") {
    const auto valid =
        local_sdk::parse_install_arguments({"--local", "--profile", "trace", "--print-path"},
                                           "1.0.0");
    REQUIRE(valid.ok);
    REQUIRE(valid.from_local);
    REQUIRE(valid.print_path);
    REQUIRE(valid.profile == local_sdk::kTraceProfileName);

    // Control: the same shape without --local is still rejected, so a passing
    // case above is the parser accepting the profile rather than accepting
    // everything.
    REQUIRE_FALSE(local_sdk::parse_install_arguments({"--profile", "trace"}, "1.0.0").ok);
    REQUIRE_FALSE(
        local_sdk::parse_install_arguments({"--local", "--profile", "tracing"}, "1.0.0").ok);
    REQUIRE_FALSE(local_sdk::parse_install_arguments(
                      {"--local", "--profile", "trace", "--version", "1.0.0"}, "1.0.0")
                      .ok);
}

TEST_CASE("trace SDK installs under its own immutable root", "[cli][sdk][trace]") {
    const auto traced = local_sdk::profile_paths("/tmp/pulp-home", trace_identity());
    const auto forge = local_sdk::profile_paths("/tmp/pulp-home", identity());

    REQUIRE(traced.install_prefix.string().find("sdk-dev/trace-v1/darwin-arm64") !=
            std::string::npos);
    REQUIRE(forge.install_prefix.string().find("sdk-dev/forge-v1/darwin-arm64") !=
            std::string::npos);
    // Same source and toolchain, different compiled output: the prefixes must
    // not collide, or one profile would silently serve the other's archives.
    REQUIRE(traced.install_prefix != forge.install_prefix);
    REQUIRE(traced.input_fingerprint != forge.input_fingerprint);
    REQUIRE(traced.build_dir != forge.build_dir);
}

TEST_CASE("trace SDK configure enables tracing and forge-dev does not", "[cli][sdk][trace]") {
    const auto traced = local_sdk::configure_arguments("/source", "/build", "/stage",
                                                       trace_identity(), std::nullopt);
    const auto forge =
        local_sdk::configure_arguments("/source", "/build", "/stage", identity(), std::nullopt);
    const auto has = [](const std::vector<std::string>& args, const std::string& value) {
        return std::find(args.begin(), args.end(), value) != args.end();
    };

    REQUIRE(has(traced, "-DPULP_TRACING=ON"));
    REQUIRE_FALSE(has(forge, "-DPULP_TRACING=ON"));
    // Control: both still pin the shared capability set, so the assertion above
    // is about tracing rather than about one list being empty.
    REQUIRE(has(traced, "-DPULP_ENABLE_GPU=ON"));
    REQUIRE(has(forge, "-DPULP_ENABLE_GPU=ON"));
}

TEST_CASE("trace SDK validation accepts a build that really carries Perfetto",
          "[cli][sdk][trace]") {
    TempDir tmp;
    const auto expected = trace_identity();
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, expected);
    plant_tracing_evidence(prefix, build);

    const auto validation =
        local_sdk::validate_staged_install(prefix, build, expected, "/source/external/skia-build");
    INFO((validation.errors.empty() ? std::string{} : validation.errors.front()));
    REQUIRE(validation.ok);
}

TEST_CASE("trace SDK validation rejects a release build wearing the trace profile",
          "[cli][sdk][trace]") {
    // The mislabeled-SDK regression. A directory that claims the trace profile
    // while holding an ordinary release build must never publish: this is
    // exactly the state a hand-copied `<version>-trace` prefix was in.
    TempDir tmp;
    const auto expected = trace_identity();
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, expected);
    // Deliberately no plant_tracing_evidence: release-shaped contents.

    const auto validation =
        local_sdk::validate_staged_install(prefix, build, expected, "/source/external/skia-build");
    REQUIRE_FALSE(validation.ok);

    const auto says = [&](const std::string& needle) {
        return std::any_of(validation.errors.begin(), validation.errors.end(),
                           [&](const std::string& e) { return e.find(needle) != std::string::npos; });
    };
    REQUIRE(says("PULP_TRACING was not enabled"));
    REQUIRE(says("no tracing sentinel"));
    REQUIRE(says("does not declare Pulp::tracing"));

    // Control: the identical fixture validates clean under the forge-dev
    // identity, proving these three errors come from the tracing contract and
    // not from a broken fixture.
    REQUIRE(local_sdk::validate_staged_install(prefix, build, identity(),
                                               "/source/external/skia-build")
                .ok);
}

TEST_CASE("forge-dev validation rejects a build that quietly enabled tracing",
          "[cli][sdk][trace]") {
    TempDir tmp;
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, identity());
    plant_tracing_evidence(prefix, build);

    const auto validation =
        local_sdk::validate_staged_install(prefix, build, identity(), "/source/external/skia-build");
    REQUIRE_FALSE(validation.ok);
    REQUIRE(std::any_of(validation.errors.begin(), validation.errors.end(),
                        [](const std::string& e) {
                            return e.find("tracing must stay disabled") != std::string::npos;
                        }));
}

TEST_CASE("trace SDK provenance records the profile and stays non-distributable",
          "[cli][sdk][trace]") {
    const auto expected = trace_identity();
    const auto json =
        local_sdk::serialize_provenance(expected, local_sdk::input_fingerprint(expected));

    REQUIRE(json.find("\"kind\": \"development\"") != std::string::npos);
    REQUIRE(json.find("\"profile\": \"trace\"") != std::string::npos);
    REQUIRE(json.find("\"build_profile\": \"dev\"") != std::string::npos);
    REQUIRE(json.find("\"tracing\": true") != std::string::npos);
    REQUIRE(json.find("\"distribution_eligible\": false") != std::string::npos);

    // Control: the forge-dev marker has its own revision and no tracing key.
    const auto forge =
        local_sdk::serialize_provenance(identity(), local_sdk::input_fingerprint(identity()));
    REQUIRE(forge.find("\"profile\": \"forge-dev\"") != std::string::npos);
    REQUIRE(forge.find("\"profile_revision\": 5") != std::string::npos);
    REQUIRE(json.find("\"profile_revision\": 4") != std::string::npos);
    REQUIRE(forge.find("\"tracing\"") == std::string::npos);
}

// The from-source checkout SDK (`pulp sdk install` from a checkout) is a
// developer SDK by decision: it stays on the dev profile so hot reload and the
// dev bridge keep working for a project built against it, while the stripped
// flags are still passed explicitly. The configure is read out of the source
// so a later "hardening" to the release profile fails here, not in a
// developer's loop.
TEST_CASE("the from-source checkout SDK configures with the dev profile", "[cli][sdk][checkout]") {
    const auto source = read_file(fs::path{PULP_SOURCE_DIR} / "tools" / "cli" / "cli_sdk.cpp");
    const auto begin = source.find("fs::path ensure_checkout_sdk(");
    REQUIRE(begin != std::string::npos);
    const auto end = source.find("\n}\n", begin);
    REQUIRE(end != std::string::npos);
    const auto body = source.substr(begin, end - begin);
    const auto contains = [&](const char* text) { return body.find(text) != std::string::npos; };

    REQUIRE(contains("cmake -S "));
    REQUIRE(contains("-DPULP_PROFILE=dev"));
    REQUIRE_FALSE(contains("-DPULP_PROFILE=release"));
    // The dev profile enforces nothing, so the stripped set stays explicit.
    REQUIRE(contains("-DPULP_BUILD_TESTS=OFF"));
    REQUIRE(contains("-DPULP_BUILD_EXAMPLES=OFF"));
    REQUIRE(contains("-DPULP_ENABLE_AUDIO_PROBES=OFF"));
    REQUIRE(contains("-DPULP_DEV_BRIDGE_EXEC=OFF"));
    // Named, so the platform's source default cannot change this SDK's UI.
    REQUIRE(contains("-DPULP_UI_FROM_VELLUM_IN_TREE=OFF"));
}

// The Vellum-mode development SDK: forge-dev's feature set with Pulp's UI served
// from the pulp.lock-pinned Vellum.
namespace {

constexpr const char* kLockVellumDigest =
    "6425c4e567eabb75bfc1c37408d2b92da03f04ccdd8582e249d1ea9a3921f2e3";

local_sdk::Identity vellum_identity() {
    auto i = identity();
    i.profile = local_sdk::Profile::forge_dev_vellum;
    i.vellum_tag = "v0.2.5";
    i.vellum_sdk_digest = kLockVellumDigest;
    return i;
}

const std::vector<std::string> kVellumModeFlags = {
    "-DPULP_ENABLE_PULP_VELLUM=ON",
    "-DPULP_ENABLE_PULP_VELLUM_AUDIO=ON",
    "-DPULP_ENABLE_PULP_VELLUM_SCRIPTED=ON",
    "-DPULP_ENABLE_PULP_VELLUM_GRAPH=ON",
    "-DPULP_ENABLE_PULP_VELLUM_COMPONENTS=ON",
    "-DPULP_UI_FROM_VELLUM_IN_TREE=ON",
    "-DPULP_GPU_AUDIO_EXACT_PROVIDER_PROOF=OFF",
    "-DPULP_VELLUM=pinned",
};

// What a real Vellum-mode install leaves behind: the cache records the mode,
// the installed PulpConfig records it for consumers, and the pinned Vellum is
// staged inside the prefix with the provenance its install verified.
void plant_vellum_evidence(const fs::path& prefix, const fs::path& build,
                           const std::string& recorded_digest = kLockVellumDigest) {
    write_file(build / "CMakeCache.txt", "CMAKE_BUILD_TYPE:STRING=Release\n"
                                         "CMAKE_OSX_ARCHITECTURES:STRING=arm64\n"
                                         "CMAKE_OSX_DEPLOYMENT_TARGET:STRING=13.4\n"
                                         "SKIA_DIR:PATH=/source/external/skia-build\n"
                                         "PULP_ENABLE_GPU:BOOL=ON\n"
                                         "PULP_HAS_SKIA:INTERNAL=TRUE\n"
                                         "PULP_ENABLE_DESIGN_IMPORT:BOOL=ON\n"
                                         "PULP_BUILD_WEBVIEW:BOOL=ON\n"
                                         "PULP_HAS_VST3:INTERNAL=TRUE\n"
                                         "PULP_HAS_AUSDK:INTERNAL=TRUE\n"
                                         "PULP_HAS_CLAP:INTERNAL=TRUE\n"
                                         "PULP_ENABLE_AUDIO_PROBES:BOOL=OFF\n"
                                         "PULP_ENABLE_INSPECTOR:BOOL=OFF\n"
                                         "PULP_DEV_BRIDGE_EXEC:BOOL=OFF\n"
                                         "PULP_PROFILE:STRING=dev\n"
                                         "PULP_ENABLE_PULP_VELLUM:BOOL=ON\n"
                                         "PULP_ENABLE_PULP_VELLUM_AUDIO:BOOL=ON\n"
                                         "PULP_ENABLE_PULP_VELLUM_SCRIPTED:BOOL=ON\n"
                                         "PULP_ENABLE_PULP_VELLUM_GRAPH:BOOL=ON\n"
                                         "PULP_ENABLE_PULP_VELLUM_COMPONENTS:BOOL=ON\n"
                                         "PULP_UI_FROM_VELLUM_IN_TREE:BOOL=ON\n"
                                         "PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF:BOOL=OFF\n");
    write_file(prefix / "lib/cmake/Pulp/PulpConfig.cmake",
               "# config\nset(PULP_SDK_UI_FROM_VELLUM \"ON\")\n");
    // Pulp's own UI libraries are not exported in this mode; PulpConfig defines
    // Pulp::render and its siblings over Vellum through the compat module.
    write_file(prefix / "lib/cmake/Pulp/PulpTargets.cmake",
               "Pulp::format Pulp::standalone Pulp::clap Pulp::vst3-sdk Pulp::ausdk\n");
    write_file(prefix / "lib/cmake/Pulp/PulpVellumUiCompat.cmake",
               "function(pulp_define_vellum_ui_compat_targets)\nendfunction()\n");
    write_file(prefix / "share/pulp/vellum-sdk/0.2.5/pulp-vellum-provenance.json",
               "{\n  \"lock_sdk_digest\" : \"" + recorded_digest +
                   "\",\n  \"lock_tag\" : \"v0.2.5\",\n"
                   "  \"schema\" : \"pulp.vellum-sdk-provenance.v1\",\n"
                   "  \"source\" : \"pinned-release\",\n  \"verified\" : true\n}\n");
}

bool says(const local_sdk::Validation& v, const std::string& needle) {
    return std::any_of(v.errors.begin(), v.errors.end(),
                       [&](const std::string& e) { return e.find(needle) != std::string::npos; });
}

} // namespace

TEST_CASE("only pinned Vellum web archives are verified outside the native ARM slice pass",
          "[cli][sdk][forge-dev][web]") {
    const TempDir dir;
    auto member = [](std::string name, const std::string& contents) {
        name.resize(48, ' ');
        auto header = name + std::to_string(contents.size());
        header.resize(58, ' ');
        return header + "`\n" + contents + (contents.size() % 2 ? "\n" : "");
    };
    const std::string ar = "!<arch>\n";
    const std::string object("\0asm\1\0\0\0", 8);
    const auto web =
        ar + member("/", "symbols") + member("//", "engine.o/\n") + member("/0", object);
    const auto pinned = [&](const fs::path& file, const local_sdk::Identity& sdk) {
        return local_sdk::is_pinned_vellum_web_archive(dir.path, file, sdk);
    };
    auto expected = vellum_identity();
    const fs::path root = "share/pulp/vellum-sdk/0.2.5";
    const auto wasm = root / "web/view/lib/libskresources.a";
    CHECK_FALSE(pinned(wasm, expected));
    const std::string x86("\xcf\xfa\xed\xfe\x07\0\0\x01", 8);
    const auto intel = member("native.o/", x86);
    const auto second = member("/0", object + "x");
    for (const auto& invalid :
         {ar, ar + member("/", "symbols"), ar + intel, web + intel, web + member("/0", x86),
          web + member("/ native.o/", x86), web + second.substr(0, second.size() - 1) + "x",
          web + member("old.o/", std::string("\0asm\2\0\0\0", 8)),
          web + member("bad/", object).replace(48, 10, "8invalid  "),
          web + member("bad/", object).replace(48, 10, "-1        "),
          web + member("bad/", object).replace(48, 10, "9999999999"),
          web + member("w.o/", object.substr(0, 7)), web + second.substr(0, second.size() - 1),
          web + "x", web.substr(0, web.size() - 1), ar + std::string(58, ' ') + "`\n",
          std::string("!<thin>\n") + member("w.o/", object)}) {
        write_file(dir.path / wasm, invalid);
        CHECK_FALSE(pinned(wasm, expected));
    }
    CHECK(local_sdk::archive_slice_action(wasm, "x86_64") == local_sdk::ArchiveSliceAction::Reject);
    write_file(dir.path / wasm, web + second);
    CHECK(pinned(wasm, expected));
    const auto view = root / "web/view/lib/libvellum_web_view.a";
    write_file(dir.path / view, ar + member("v.o/", object));
    CHECK(pinned(view, expected));
    for (const auto& path :
         {root / "sdk/lib/libskresources.a", root / "web/view/lib-copy/libskresources.a",
          root / "web/view/lib/child/libskresources.a", root / "web/view/lib/libskresources.so",
          root / "web/view/lib/../lib/libskresources.a",
          root / "web/view/lib/../../../sdk/lib/libskresources.a",
          fs::path("share/pulp/vellum-sdk/0.2.50/web/view/lib/libskresources.a"),
          fs::path("external/skia-build/web/view/lib/libskresources.a"),
          fs::path("lib/libskresources.a")}) {
        CAPTURE(path);
        write_file(dir.path / path, web);
        CHECK_FALSE(pinned(path, expected));
        CHECK(local_sdk::archive_slice_action(path, "") == local_sdk::ArchiveSliceAction::Reject);
    }
    for (const auto profile : {local_sdk::Profile::forge_dev, local_sdk::Profile::trace}) {
        auto other = expected;
        other.profile = profile;
        CHECK_FALSE(pinned(wasm, other));
    }
    for (const auto* tag : {"", "v", "v.", "v..", "v/foo", "v0.2.6", "v../0.2.5"}) {
        auto other = expected;
        other.vellum_tag = tag;
        CHECK_FALSE(pinned(wasm, other));
    }
    for (const auto& digest : {std::string{}, std::string(63, 'a'), std::string(64, 'X')}) {
        auto other = expected;
        other.vellum_sdk_digest = digest;
        CHECK_FALSE(pinned(wasm, other));
    }
    for (const auto* invalid : {"beta/0.2.5", "a\\b", "C:drive", ".."}) {
        auto other = expected;
        other.vellum_tag = "v" + std::string(invalid);
        const auto nested =
            fs::path("share/pulp/vellum-sdk") / invalid / "web/view/lib/libskresources.a";
        CHECK_FALSE(pinned(nested, other));
    }
}

TEST_CASE("existing development SDK profiles keep their fingerprints", "[cli][sdk][forge-dev]") {
    // Pinned values: adding a profile must not move a forge-dev or trace prefix,
    // or every SDK a developer already built would be rebuilt for nothing.
    REQUIRE(local_sdk::input_fingerprint(identity()) == "c20c6c50c1fa");
    REQUIRE(local_sdk::input_fingerprint(trace_identity()) == "99b11280be99");
}

TEST_CASE("Vellum-mode SDK install arguments parse beside forge-dev",
          "[cli][sdk][forge-dev-vellum]") {
    const auto valid = local_sdk::parse_install_arguments(
        {"--local", "--profile", "forge-dev-vellum", "--print-path"}, "1.0.0");
    REQUIRE(valid.ok);
    REQUIRE(valid.print_path);
    REQUIRE(valid.profile == local_sdk::kForgeVellumProfileName);
    REQUIRE_FALSE(
        local_sdk::parse_install_arguments({"--profile", "forge-dev-vellum"}, "1.0.0").ok);
    REQUIRE_FALSE(
        local_sdk::parse_install_arguments({"--local", "--profile", "vellum"}, "1.0.0").ok);
}

TEST_CASE("Vellum-mode SDK installs under its own immutable root", "[cli][sdk][forge-dev-vellum]") {
    const auto vellum = local_sdk::profile_paths("/tmp/pulp-home", vellum_identity());
    const auto forge = local_sdk::profile_paths("/tmp/pulp-home", identity());
    REQUIRE(vellum.install_prefix.string().find("sdk-dev/forge-vellum-v1/darwin-arm64") !=
            std::string::npos);
    REQUIRE(vellum.input_fingerprint != forge.input_fingerprint);

    // The pinned Vellum is an input: a different lock digest is a different SDK.
    auto other = vellum_identity();
    other.vellum_sdk_digest = std::string(64, 'e');
    REQUIRE(local_sdk::input_fingerprint(other) != vellum.input_fingerprint);
    auto other_tag = vellum_identity();
    other_tag.vellum_tag = "v0.2.6";
    REQUIRE(local_sdk::input_fingerprint(other_tag) != vellum.input_fingerprint);
}

TEST_CASE("Vellum-mode SDK configure turns the mode on and forge-dev does not",
          "[cli][sdk][forge-dev-vellum]") {
    const auto vellum = local_sdk::configure_arguments("/source", "/build", "/stage",
                                                       vellum_identity(), std::nullopt);
    const auto forge =
        local_sdk::configure_arguments("/source", "/build", "/stage", identity(), std::nullopt);
    const auto has = [](const std::vector<std::string>& args, const std::string& value) {
        return std::find(args.begin(), args.end(), value) != args.end();
    };
    for (const auto& flag : kVellumModeFlags) {
        INFO(flag);
        REQUIRE(has(vellum, flag));
        REQUIRE_FALSE(has(forge, flag));
    }
    // Control: both carry the shared development set.
    REQUIRE(has(vellum, "-DPULP_ENABLE_DESIGN_IMPORT=ON"));
    REQUIRE(has(vellum, "-DPULP_PROFILE=dev"));
    REQUIRE(has(forge, "-DPULP_ENABLE_DESIGN_IMPORT=ON"));
    // forge-dev and trace name the mode OFF, so a platform whose source default
    // is Vellum still builds the UI their validator requires.
    const auto trace = local_sdk::configure_arguments("/source", "/build", "/stage",
                                                      trace_identity(), std::nullopt);
    REQUIRE(has(forge, "-DPULP_UI_FROM_VELLUM_IN_TREE=OFF"));
    REQUIRE(has(trace, "-DPULP_UI_FROM_VELLUM_IN_TREE=OFF"));
    REQUIRE_FALSE(has(vellum, "-DPULP_UI_FROM_VELLUM_IN_TREE=OFF"));
}

TEST_CASE("Vellum-mode SDK validation accepts a build that really serves UI from Vellum",
          "[cli][sdk][forge-dev-vellum]") {
    TempDir tmp;
    const auto expected = vellum_identity();
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, expected);
    plant_vellum_evidence(prefix, build);

    const auto staged =
        local_sdk::validate_staged_install(prefix, build, expected, "/source/external/skia-build");
    INFO((staged.errors.empty() ? std::string{} : staged.errors.front()));
    REQUIRE(staged.ok);
}

TEST_CASE("published Vellum SDKs must pass a fresh comparison on every use",
          "[cli][sdk][forge-dev-vellum]") {
    TempDir tmp;
    const auto expected = vellum_identity();
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, expected);
    plant_vellum_evidence(prefix, build);
    const auto provenance = prefix / "sdk-provenance.json";
    write_file(provenance,
               local_sdk::serialize_provenance(expected, local_sdk::input_fingerprint(expected)));
    const auto relative = fs::path("share/pulp/vellum-sdk/0.2.5/web/view/lib/test.a");
    write_file(prefix / relative, "pinned");
    int checks = 0;
    const auto verify = [&](const fs::path& installed) {
        ++checks;
        CHECK(installed == prefix);
        std::ifstream stream(installed / relative, std::ios::binary);
        std::string contents;
        return std::getline(stream, contents) && contents == "pinned";
    };
    REQUIRE_FALSE(local_sdk::validate_published_install(prefix, expected).ok);
    REQUIRE(local_sdk::validate_published_install(prefix, expected, verify).ok);
    write_file(prefix / relative, "pinned!");
    const auto invalid = local_sdk::validate_published_install(prefix, expected, verify);
    REQUIRE_FALSE(invalid.ok);
    CHECK(says(invalid, "pinned SDK archive"));
    CHECK(checks == 2);

    write_file(provenance, "{}");
    REQUIRE_FALSE(local_sdk::validate_published_install(prefix, expected, verify).ok);
    CHECK(checks == 2);
}

TEST_CASE("Vellum-mode SDK validation rejects a default-mode build wearing the profile",
          "[cli][sdk][forge-dev-vellum]") {
    TempDir tmp;
    const auto expected = vellum_identity();
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, expected);
    // Deliberately no plant_vellum_evidence: Pulp's own UI, no staged Vellum.

    const auto staged =
        local_sdk::validate_staged_install(prefix, build, expected, "/source/external/skia-build");
    REQUIRE_FALSE(staged.ok);
    REQUIRE(says(staged, "PULP_UI_FROM_VELLUM_IN_TREE was not enabled"));
    REQUIRE(says(staged, "PULP_ENABLE_PULP_VELLUM_GRAPH was not enabled"));
    REQUIRE(says(staged, "does not record PULP_SDK_UI_FROM_VELLUM ON"));
    REQUIRE(says(staged, "no verified pinned Vellum provenance"));

    // Control: the same fixture is a valid forge-dev SDK, so the errors above
    // come from the Vellum contract and not from a broken fixture.
    REQUIRE(
        local_sdk::validate_staged_install(prefix, build, identity(), "/source/external/skia-build")
            .ok);
}

TEST_CASE("Vellum-mode SDK validation requires the Vellum-backed GPU runtime",
          "[cli][sdk][forge-dev-vellum]") {
    TempDir tmp;
    const auto expected = vellum_identity();
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, expected);
    plant_vellum_evidence(prefix, build);
    fs::remove(prefix / "lib/cmake/Pulp/PulpVellumUiCompat.cmake");

    const auto staged =
        local_sdk::validate_staged_install(prefix, build, expected, "/source/external/skia-build");
    REQUIRE_FALSE(staged.ok);
    REQUIRE(says(staged, "does not expose the GPU runtime"));
}

TEST_CASE("Vellum-mode SDK validation rejects an importer its provenance calls absent",
          "[cli][sdk][forge-dev-vellum]") {
    TempDir tmp;
    const auto expected = vellum_identity();
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, expected);
    plant_vellum_evidence(prefix, build);
    write_file(prefix / "bin/pulp-import-design", "importer");

    const auto staged =
        local_sdk::validate_staged_install(prefix, build, expected, "/source/external/skia-build");
    REQUIRE_FALSE(staged.ok);
    REQUIRE(says(staged, "ships bin/pulp-import-design"));
}

TEST_CASE("only the Vellum-mode SDK publishes without a capability handoff",
          "[cli][sdk][forge-dev-vellum]") {
    REQUIRE(local_sdk::requires_capability_handoff(local_sdk::Profile::forge_dev));
    REQUIRE(local_sdk::requires_capability_handoff(local_sdk::Profile::trace));
    REQUIRE_FALSE(local_sdk::requires_capability_handoff(local_sdk::Profile::forge_dev_vellum));
}

TEST_CASE("Vellum-mode SDK validation rejects a Vellum other than the lock's",
          "[cli][sdk][forge-dev-vellum]") {
    TempDir tmp;
    const auto expected = vellum_identity();
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, expected);
    plant_vellum_evidence(prefix, build, std::string(64, 'f'));

    const auto staged =
        local_sdk::validate_staged_install(prefix, build, expected, "/source/external/skia-build");
    REQUIRE_FALSE(staged.ok);
    REQUIRE(says(staged, "no verified pinned Vellum provenance"));
}

TEST_CASE("forge-dev validation rejects a build that quietly served UI from Vellum",
          "[cli][sdk][forge-dev-vellum]") {
    TempDir tmp;
    const auto prefix = tmp.path / "prefix";
    const auto build = tmp.path / "build";
    plant_install(prefix, build, identity());
    plant_vellum_evidence(prefix, build);

    const auto staged = local_sdk::validate_staged_install(prefix, build, identity(),
                                                           "/source/external/skia-build");
    REQUIRE_FALSE(staged.ok);
    // Two independent readings: the build cache, and the installed PulpConfig a
    // consumer reads.
    REQUIRE(says(staged, "PULP_UI_FROM_VELLUM_IN_TREE is ON in the build cache"));
    REQUIRE(says(staged, "the installed PulpConfig serves UI from Vellum"));
}

TEST_CASE("Vellum-mode SDK provenance records the mode and the pinned Vellum",
          "[cli][sdk][forge-dev-vellum]") {
    const auto expected = vellum_identity();
    const auto json =
        local_sdk::serialize_provenance(expected, local_sdk::input_fingerprint(expected));
    REQUIRE(json.find("\"kind\": \"development\"") != std::string::npos);
    REQUIRE(json.find("\"distribution_eligible\": false") != std::string::npos);
    REQUIRE(json.find("\"profile\": \"forge-dev-vellum\"") != std::string::npos);
    REQUIRE(json.find("\"profile_revision\": 1") != std::string::npos);
    REQUIRE(json.find("\"ui_from_vellum\": true") != std::string::npos);
    REQUIRE(json.find("\"design_importer_executable\": false") != std::string::npos);
    REQUIRE(json.find("\"vellum_tag\": \"v0.2.5\"") != std::string::npos);
    REQUIRE(json.find(std::string("\"vellum_sdk_digest\": \"") + kLockVellumDigest + "\"") !=
            std::string::npos);

    // Control: forge-dev and trace say nothing about Vellum.
    const auto forge =
        local_sdk::serialize_provenance(identity(), local_sdk::input_fingerprint(identity()));
    REQUIRE(forge.find("vellum") == std::string::npos);
    const auto traced = local_sdk::serialize_provenance(
        trace_identity(), local_sdk::input_fingerprint(trace_identity()));
    REQUIRE(traced.find("vellum") == std::string::npos);
}
