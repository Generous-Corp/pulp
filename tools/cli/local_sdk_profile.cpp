// local_sdk_profile.cpp — pure policy and validation for local dev SDK installs.

#include "local_sdk_profile.hpp"

#include "json_writer.hpp"
#include "ship_tracing_guard.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string_view>

namespace pulp::cli::local_sdk {
namespace {

std::string trim_copy(std::string value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())))
        value.erase(value.begin());
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())))
        value.pop_back();
    return value;
}

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return {};
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void require(bool condition, std::string message, Validation& out) {
    if (!condition)
        out.errors.push_back(std::move(message));
}

bool cache_true(const std::map<std::string, std::string>& cache, const std::string& key) {
    auto it = cache.find(key);
    if (it == cache.end())
        return false;
    auto value = it->second;
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return value == "ON" || value == "TRUE" || value == "1";
}

const char* profile_name_for(const Identity& i) {
    return profile_name(i.profile);
}

int profile_revision_for(const Identity& i) {
    switch (i.profile) {
    case Profile::trace:
        return kTraceProfileRevision;
    case Profile::forge_dev_vellum:
        return kForgeVellumProfileRevision;
    case Profile::forge_dev:
        break;
    }
    return kForgeProfileRevision;
}

// Vellum's web toolchain emits regular GNU ar files. Inspect every object,
// including repeated names. A native or unknown format must still pass lipo.
bool contains_only_wasm(const fs::path& path) {
    std::error_code error;
    if (!fs::is_regular_file(fs::symlink_status(path, error)))
        return false;
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    std::streamoff remaining = in.tellg();
    char magic[8];
    if (!in.seekg(0) || !in.read(magic, 8) || std::string_view(magic, 8) != "!<arch>\n")
        return false;
    remaining -= 8;
    bool found = false;
    while (remaining > 0) {
        char bytes[60];
        if (!in.read(bytes, 60))
            return false;
        const std::string_view header(bytes, 60);
        if (!header.ends_with("`\n"))
            return false;
        auto field = header.substr(48, 10);
        field = field.substr(0, field.find_last_not_of(' ') + 1);
        if (field.empty() || field.front() == '-')
            return false;
        std::streamoff size = 0;
        const auto end = field.data() + field.size();
        auto [next, ec] = std::from_chars(field.data(), end, size);
        remaining -= 60;
        if (ec != std::errc{} || next != end || size > remaining)
            return false;
        auto name = header.substr(0, 16);
        name = name.substr(0, name.find_last_not_of(' ') + 1);
        const bool table = name == "/" || name == "//" || name == "/SYM64/";
        if (!table) {
            if (name.empty() || size < 8 || !in.read(magic, 8) ||
                std::string_view(magic, 8) != std::string_view("\0asm\1\0\0\0", 8))
                return false;
            found = true;
        }
        if (!in.seekg(table ? size : size - 8, std::ios::cur))
            return false;
        if (size % 2 && in.get() != '\n')
            return false;
        remaining -= size + size % 2;
    }
    return found && remaining == 0;
}

bool vellum_mode(const Identity& i) {
    return i.profile == Profile::forge_dev_vellum;
}

// The options the Vellum UI mode needs. Each one must reach the cache;
// PULP_UI_FROM_VELLUM_IN_TREE refuses to configure without the integration
// packages behind it.
constexpr const char* kVellumModeOptions[] = {
    "PULP_ENABLE_PULP_VELLUM",
    "PULP_ENABLE_PULP_VELLUM_AUDIO",
    "PULP_ENABLE_PULP_VELLUM_SCRIPTED",
    "PULP_ENABLE_PULP_VELLUM_GRAPH",
    "PULP_ENABLE_PULP_VELLUM_COMPONENTS",
    "PULP_UI_FROM_VELLUM_IN_TREE",
};

std::string strip_spaces(std::string text) {
    text.erase(std::remove_if(text.begin(), text.end(),
                              [](unsigned char c) { return std::isspace(c) != 0; }),
               text.end());
    return text;
}

// The installed SDK, read the way a consumer reads it: PulpConfig records the
// UI mode, and a Vellum-mode prefix carries the pinned Vellum its install
// verified against pulp.lock. Checked for both the staged and the published
// prefix, so a published SDK can never drift from its profile.
void check_installed_ui_mode(const fs::path& prefix, const Identity& expected, Validation& out) {
    const auto config = read_file(prefix / "lib" / "cmake" / "Pulp" / "PulpConfig.cmake");
    const bool records_vellum =
        config.find("set(PULP_SDK_UI_FROM_VELLUM \"ON\")") != std::string::npos;
    if (!vellum_mode(expected)) {
        require(!records_vellum,
                "the installed PulpConfig serves UI from Vellum; Vellum UI mode must stay off "
                "outside the forge-dev-vellum profile",
                out);
        return;
    }
    require(records_vellum, "the installed PulpConfig does not record PULP_SDK_UI_FROM_VELLUM ON",
            out);
    // The provenance records the importer as absent; an SDK that ships one
    // anyway would make that record false.
    require(!fs::exists(prefix / "bin" / "pulp-import-design"),
            "a Vellum-mode SDK ships bin/pulp-import-design, which its provenance records as "
            "absent",
            out);
    auto version = expected.vellum_tag;
    if (!version.empty() && version.front() == 'v')
        version.erase(version.begin());
    const auto provenance = strip_spaces(read_file(prefix / "share" / "pulp" / "vellum-sdk" /
                                                   version / "pulp-vellum-provenance.json"));
    const bool pinned =
        !expected.vellum_sdk_digest.empty() && !expected.vellum_tag.empty() &&
        provenance.find("\"lock_sdk_digest\":\"" + expected.vellum_sdk_digest + "\"") !=
            std::string::npos &&
        provenance.find("\"lock_tag\":\"" + expected.vellum_tag + "\"") != std::string::npos &&
        provenance.find("\"source\":\"pinned-release\"") != std::string::npos &&
        provenance.find("\"verified\":true") != std::string::npos;
    require(pinned,
            "the installed SDK carries no verified pinned Vellum provenance for " +
                expected.vellum_tag + " (" + expected.vellum_sdk_digest + ")",
            out);
}

std::string normalized_identity(const Identity& i) {
    std::ostringstream out;
    // The serialization is exact text: a profile revision bump moves every
    // prefix of that profile to a new fingerprint, so an installed SDK whose
    // provenance predates a field (bridge_exec) is rebuilt rather than reused.
    out << "profile=" << profile_name_for(i) << "\n"
        << "revision=" << profile_revision_for(i) << "\n"
        << "sdk_version=" << i.sdk_version << "\n"
        << "source_git_sha=" << i.source_git_sha << "\n"
        << "platform=" << i.platform << "\n"
        << "cmake_version=" << i.cmake_version << "\n"
        << "generator=" << i.generator << "\n"
        << "compiler=" << i.compiler << "\n"
        << "macos_sdk=" << i.macos_sdk << "\n"
        << "deployment_target=" << i.deployment_target << "\n"
        << "skia=" << i.skia_identity << "\n"
        << "vst3=" << i.vst3_git_sha << "\n"
        << "ausdk=" << i.ausdk_git_sha << "\n";
    // Appended only for the Vellum profile, so forge-dev and trace keep the
    // exact text, and so the fingerprints, of every prefix already built.
    if (vellum_mode(i))
        out << "ui_from_vellum=1\n"
            << "vellum_tag=" << i.vellum_tag << "\n"
            << "vellum_sdk_digest=" << i.vellum_sdk_digest << "\n";
    return out.str();
}

// This is an address, not a security checksum. FNV-1a keeps the standalone
// policy module dependency-free; the full unhashed inputs remain in provenance.
std::string fnv1a_64_hex(const std::string& text) {
    std::uint64_t value = 14695981039346656037ull;
    for (unsigned char byte : text) {
        value ^= byte;
        value *= 1099511628211ull;
    }
    std::ostringstream out;
    out << std::hex << std::setfill('0') << std::setw(16) << value;
    return out.str();
}

Validation validate_common(const fs::path& prefix, const Identity& expected) {
    Validation out;
    const auto config = prefix / "lib" / "cmake" / "Pulp" / "PulpConfig.cmake";
    const auto targets = prefix / "lib" / "cmake" / "Pulp" / "PulpTargets.cmake";
    const auto build_type = trim_copy(read_file(prefix / "sdk_build_type.txt"));
    const auto version = trim_copy(read_file(prefix / "version.txt"));
    const auto build_info = read_file(prefix / "include" / "pulp" / "runtime" / "build_info.hpp");

    require(fs::is_regular_file(config), "PulpConfig.cmake is missing", out);
    require(fs::is_regular_file(targets), "PulpTargets.cmake is missing", out);
    require(build_type == "Release", "SDK build type is not Release", out);
    require(version == expected.sdk_version, "SDK version marker does not match", out);
    require(build_info.find("kBuildType   = \"Release\"") != std::string::npos,
            "installed build_info.hpp is not Release", out);
    require(build_info.find("kGitDirty                = false") != std::string::npos,
            "installed build_info.hpp reports a dirty source tree", out);
    require(!expected.source_git_sha.empty() &&
                build_info.find(expected.source_git_sha.substr(0, 7)) != std::string::npos,
            "installed build_info.hpp does not match the source commit", out);

    const auto targets_text = read_file(targets);
    require(targets_text.find("Pulp::clap") != std::string::npos,
            "installed SDK does not expose CLAP", out);
    require(targets_text.find("Pulp::vst3-sdk") != std::string::npos,
            "installed SDK does not expose VST3", out);
    require(targets_text.find("Pulp::ausdk") != std::string::npos,
            "installed SDK does not expose Audio Unit", out);
    if (vellum_mode(expected)) {
        // Pulp's own render library is not built in this mode: find_package(Pulp)
        // defines Pulp::render (with view, canvas and design-import) over the
        // bundled Vellum, through the compat module PulpConfig includes.
        const auto compat =
            read_file(prefix / "lib" / "cmake" / "Pulp" / "PulpVellumUiCompat.cmake");
        require(compat.find("pulp_define_vellum_ui_compat_targets") != std::string::npos,
                "installed SDK does not expose the GPU runtime (no Vellum UI compat targets)", out);
    } else {
        require(targets_text.find("Pulp::render") != std::string::npos,
                "installed SDK does not expose the GPU runtime", out);
    }
    require(targets_text.find("Pulp::standalone") != std::string::npos,
            "installed SDK does not expose the standalone application runtime", out);
    require(targets_text.find("Pulp::format") != std::string::npos,
            "installed SDK does not expose the plugin format runtime", out);

    out.ok = out.errors.empty();
    return out;
}

} // namespace

const char* profile_name(Profile profile) {
    switch (profile) {
    case Profile::trace:
        return kTraceProfileName;
    case Profile::forge_dev_vellum:
        return kForgeVellumProfileName;
    case Profile::forge_dev:
        break;
    }
    return kForgeProfileName;
}

bool operator==(const Identity& lhs, const Identity& rhs) {
    return lhs.sdk_version == rhs.sdk_version && lhs.source_git_sha == rhs.source_git_sha &&
           lhs.platform == rhs.platform && lhs.cmake_version == rhs.cmake_version &&
           lhs.generator == rhs.generator && lhs.compiler == rhs.compiler &&
           lhs.macos_sdk == rhs.macos_sdk && lhs.deployment_target == rhs.deployment_target &&
           lhs.skia_identity == rhs.skia_identity && lhs.vst3_git_sha == rhs.vst3_git_sha &&
           lhs.ausdk_git_sha == rhs.ausdk_git_sha && lhs.profile == rhs.profile &&
           lhs.vellum_tag == rhs.vellum_tag && lhs.vellum_sdk_digest == rhs.vellum_sdk_digest;
}

InstallRequest parse_install_arguments(const std::vector<std::string>& args,
                                       const std::string& default_version) {
    InstallRequest out;
    out.version = default_version;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& arg = args[i];
        if (arg == "--local") {
            out.from_local = true;
        } else if (arg == "--print-path") {
            out.print_path = true;
        } else if (arg == "--profile" || arg == "--version") {
            if (i + 1 >= args.size() || (!args[i + 1].empty() && args[i + 1].front() == '-')) {
                out.error = arg + " requires a value";
                return out;
            }
            if (arg == "--profile")
                out.profile = args[++i];
            else {
                out.version = args[++i];
                out.version_explicit = true;
            }
        } else if (!arg.empty() && arg.front() == '-') {
            out.error = "unknown flag: " + arg;
            return out;
        } else {
            out.error = "unknown argument: " + arg;
            return out;
        }
    }
    const bool known_profile = out.profile == kForgeProfileName ||
                               out.profile == kTraceProfileName ||
                               out.profile == kForgeVellumProfileName;
    if (!out.profile.empty() && !known_profile) {
        out.error = "unknown local SDK profile: " + out.profile;
        return out;
    }
    if ((!out.profile.empty() || out.print_path) && !out.from_local) {
        out.error = "--profile and --print-path require --local";
        return out;
    }
    if (out.print_path && !known_profile) {
        out.error = std::string("--print-path requires --profile ") + kForgeProfileName + ", " +
                    kForgeVellumProfileName + " or " + kTraceProfileName;
        return out;
    }
    if (out.version_explicit && known_profile) {
        out.error = "--version cannot be combined with --profile " + out.profile +
                    "; the version comes from the selected checkout";
        return out;
    }
    out.ok = true;
    return out;
}

bool is_pinned_vellum_web_archive(const fs::path& prefix, const fs::path& relative_archive,
                                  const Identity& identity) {
    const auto& digest = identity.vellum_sdk_digest;
    if (!vellum_mode(identity) || relative_archive.extension() != ".a" || digest.size() != 64 ||
        !std::all_of(digest.begin(), digest.end(),
                     [](unsigned char c) { return std::isxdigit(c); }))
        return false;
    auto version = identity.vellum_tag;
    if (version.starts_with('v'))
        version.erase(0, 1);
    if (version.empty() || version == "." || version == ".." ||
        version.find_first_of("/\\:") != std::string::npos)
        return false;
    const auto web = fs::path("share/pulp/vellum-sdk") / version / "web/view/lib";
    return relative_archive.parent_path() == web && contains_only_wasm(prefix / relative_archive);
}

ArchiveSliceAction archive_slice_action(const fs::path& relative_archive,
                                        const std::string& lipo_architectures) {
    std::istringstream input(lipo_architectures);
    std::string architecture;
    bool has_arm64 = false;
    std::size_t count = 0;
    while (input >> architecture) {
        ++count;
        has_arm64 = has_arm64 || architecture == "arm64";
    }
    if (!has_arm64)
        return ArchiveSliceAction::Reject;
    auto part = relative_archive.begin();
    if (part != relative_archive.end() && *part++ == "external" && part != relative_archive.end() &&
        *part == "skia-build")
        return ArchiveSliceAction::Keep;
    return count == 1 ? ArchiveSliceAction::Keep : ArchiveSliceAction::ThinToArm64;
}

bool requires_capability_handoff(Profile profile) {
    return profile != Profile::forge_dev_vellum;
}

std::string profile_root(Profile profile) {
    switch (profile) {
    case Profile::trace:
        return "trace-v1";
    case Profile::forge_dev_vellum:
        return "forge-vellum-v1";
    case Profile::forge_dev:
        break;
    }
    return "forge-v1";
}

std::string input_fingerprint(const Identity& identity) {
    return fnv1a_64_hex(normalized_identity(identity)).substr(0, 12);
}

Paths profile_paths(const fs::path& pulp_home, const Identity& identity) {
    Paths out;
    out.input_fingerprint = input_fingerprint(identity);
    // A traced SDK lives under its own root. It is never reachable by walking
    // the release or forge-dev trees, so nothing can pick it up by accident,
    // and it can never overwrite a prefix that carries release provenance.
    const std::string root = profile_root(identity.profile);
    out.install_prefix = pulp_home / "sdk-dev" / root / identity.platform /
                         identity.source_git_sha / out.input_fingerprint;
    out.build_dir = pulp_home / "sdk-build-dev" / root / identity.platform /
                    identity.source_git_sha / out.input_fingerprint;
    return out;
}

std::vector<std::string> configure_arguments(const fs::path& source, const fs::path& build,
                                             const fs::path& install_prefix,
                                             const Identity& identity,
                                             const std::optional<fs::path>& node_runtime) {
    std::vector<std::string> args{
        "cmake", "-S", source.string(), "-B", build.string(), "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_C_COMPILER=/usr/bin/clang", "-DCMAKE_CXX_COMPILER=/usr/bin/clang++",
        "-DCMAKE_INSTALL_PREFIX=" + install_prefix.string(),
        "-DCMAKE_OSX_DEPLOYMENT_TARGET=" + identity.deployment_target,
        "-DSKIA_DIR=" + (source / "external" / "skia-build").string(), "-DPULP_MACOS_ARCH=arm64",
        "-DPULP_ENABLE_GPU=ON", "-DPULP_REQUIRE_GPU_FOR_SDK=ON", "-DPULP_ENABLE_DESIGN_IMPORT=ON",
        "-DPULP_BUILD_WEBVIEW=ON", "-DPULP_ENABLE_AUDIO_PROBES=OFF", "-DPULP_ENABLE_INSPECTOR=OFF",
        "-DPULP_BUILD_TESTS=OFF", "-DPULP_BUILD_EXAMPLES=OFF",
        // Tests OFF already implies this; it is passed explicitly because the
        // staged-install validator asserts the cache value, and a consumer
        // reads the matching `bridge_exec` provenance key.
        "-DPULP_DEV_BRIDGE_EXEC=OFF",
        // Explicit so the cache records the profile the provenance claims;
        // dev, not release, because this SDK keeps development surfaces on.
        std::string("-DPULP_PROFILE=") + kBuildProfile};
    if (identity.profile == Profile::trace) {
        // Deliberately the SAME feature set as forge-dev, plus Perfetto. A
        // traced SDK built with GPU or design-import off would produce traces
        // whose render, gpu and layout categories are empty — a profile of a
        // program the developer does not actually run.
        args.push_back("-DPULP_TRACING=ON");
    }
    if (vellum_mode(identity)) {
        for (const char* option : kVellumModeOptions)
            args.push_back(std::string("-D") + option + "=ON");
        // The exact-provider proof binds GPU audio to Pulp's own Skia/Dawn,
        // which this mode does not link, and the mode refuses it.
        args.push_back("-DPULP_GPU_AUDIO_EXACT_PROVIDER_PROOF=OFF");
        // pulp.lock's release, never latest or a tag from the environment or
        // a pulp.toml; the identity records that release.
        args.push_back("-DPULP_VELLUM=pinned");
    } else {
        // Named rather than left to the source default, which can differ per
        // platform: validate_staged_install refuses the mode in these profiles.
        args.push_back("-DPULP_UI_FROM_VELLUM_IN_TREE=OFF");
    }
    if (node_runtime)
        args.push_back("-DPULP_NODE_RUNTIME_EXECUTABLE=" + node_runtime->string());
    return args;
}

std::map<std::string, std::string> parse_cmake_cache(const fs::path& cache_path) {
    std::map<std::string, std::string> result;
    std::ifstream in(cache_path);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line.front() == '#' || line.rfind("//", 0) == 0)
            continue;
        const auto colon = line.find(':');
        const auto equals = line.find('=', colon == std::string::npos ? 0 : colon);
        if (colon == std::string::npos || equals == std::string::npos)
            continue;
        result[line.substr(0, colon)] = trim_copy(line.substr(equals + 1));
    }
    return result;
}

Validation validate_staged_install(const fs::path& prefix, const fs::path& build_dir,
                                   const Identity& expected, const fs::path& expected_skia_dir) {
    auto out = validate_common(prefix, expected);
    const auto cache = parse_cmake_cache(build_dir / "CMakeCache.txt");
    require(cache.find("CMAKE_BUILD_TYPE") != cache.end() &&
                cache.at("CMAKE_BUILD_TYPE") == "Release",
            "configured build type is not Release", out);
    require(cache.find("CMAKE_OSX_ARCHITECTURES") != cache.end() &&
                cache.at("CMAKE_OSX_ARCHITECTURES") == "arm64",
            "configured SDK architecture is not arm64", out);
    require(cache.find("CMAKE_OSX_DEPLOYMENT_TARGET") != cache.end() &&
                cache.at("CMAKE_OSX_DEPLOYMENT_TARGET") == expected.deployment_target,
            "configured macOS deployment target does not match the immutable profile", out);
    require(cache.find("SKIA_DIR") != cache.end() &&
                fs::path(cache.at("SKIA_DIR")).lexically_normal() ==
                    expected_skia_dir.lexically_normal(),
            "configured Skia directory does not match the immutable profile", out);
    require(cache_true(cache, "PULP_ENABLE_GPU"), "GPU support was not enabled", out);
    require(cache_true(cache, "PULP_HAS_SKIA"), "Skia was not resolved", out);
    require(cache_true(cache, "PULP_ENABLE_DESIGN_IMPORT"), "design import was not enabled", out);
    require(cache_true(cache, "PULP_BUILD_WEBVIEW"), "WebView support was not enabled", out);
    require(cache_true(cache, "PULP_HAS_VST3"), "VST3 SDK was not resolved", out);
    require(cache_true(cache, "PULP_HAS_AUSDK"), "AudioUnitSDK was not resolved", out);
    require(cache_true(cache, "PULP_HAS_CLAP"), "CLAP was not resolved", out);
    require(!cache_true(cache, "PULP_ENABLE_AUDIO_PROBES"),
            "audio probes must stay disabled in the SDK", out);
    require(!cache_true(cache, "PULP_ENABLE_INSPECTOR"),
            "the in-plugin inspector must stay disabled in the SDK", out);
    // The key must be PRESENT and off: a source tree too old to declare the
    // option compiles the shell bridge in unconditionally, and the provenance
    // below would then promise a `bridge_exec: false` the archive does not keep.
    require(cache.find("PULP_DEV_BRIDGE_EXEC") != cache.end() &&
                !cache_true(cache, "PULP_DEV_BRIDGE_EXEC"),
            "the shell exec/execAsync JS bridge must be compiled out of the SDK "
            "(PULP_DEV_BRIDGE_EXEC missing or ON)",
            out);
    // Same shape: the provenance below records `build_profile`, so the cache
    // must carry the profile the configure was pinned to. Missing means a source
    // tree that predates PULP_PROFILE; any other value is a different SDK.
    require(cache.find("PULP_PROFILE") != cache.end() && cache.at("PULP_PROFILE") == kBuildProfile,
            std::string("the SDK must be configured with PULP_PROFILE=") + kBuildProfile +
                " (PULP_PROFILE missing or different)",
            out);

    // Tracing is checked in BOTH directions, and that symmetry is the point.
    //
    // For a traced profile: three independent pieces of evidence must all hold
    // before the prefix is published. A directory name is not evidence — a
    // prefix promising tracing while containing no Perfetto is precisely the
    // failure mode this guard exists to eliminate, and it has happened.
    //
    // For every other profile: PULP_TRACING must be OFF, so a dev SDK can never
    // silently acquire an unshippable Perfetto ring. This branch is also what
    // gives the traced checks teeth: run them against a release-shaped build
    // and they must fail, which is asserted as a negative control in the tests.
    if (vellum_mode(expected)) {
        for (const char* option : kVellumModeOptions)
            require(cache_true(cache, option),
                    std::string(option) + " was not enabled, so this SDK does not serve its UI "
                                          "from Vellum",
                    out);
    } else {
        require(!cache_true(cache, "PULP_UI_FROM_VELLUM_IN_TREE"),
                "PULP_UI_FROM_VELLUM_IN_TREE is ON in the build cache; Vellum UI mode must "
                "stay off outside the forge-dev-vellum profile",
                out);
    }
    check_installed_ui_mode(prefix, expected, out);

    if (expected.profile == Profile::trace) {
        require(cache_true(cache, "PULP_TRACING"),
                "PULP_TRACING was not enabled, so this SDK cannot trace", out);
        // The runtime emits a retained sentinel byte-string under PULP_TRACING=ON
        // (core/runtime/src/trace.cpp). Scanning the installed archive for it
        // proves the flag reached the compiler, not merely the CMake cache.
        require(pulp::cli::file_has_tracing_sentinel(prefix / "lib" / "libpulp-runtime.a"),
                "the installed runtime archive carries no tracing sentinel, so "
                "Perfetto was not compiled in", out);
        // And that the exported package hands the tracing target to consumers;
        // without it a project compiling against this SDK fails to link.
        const auto targets = read_file(prefix / "lib" / "cmake" / "Pulp" / "PulpTargets.cmake");
        require(targets.find("Pulp::tracing") != std::string::npos,
                "the exported CMake package does not declare Pulp::tracing", out);
    } else {
        require(!cache_true(cache, "PULP_TRACING"),
                "tracing must stay disabled outside the trace profile", out);
    }

    out.ok = out.errors.empty();
    return out;
}

Validation validate_published_install(const fs::path& prefix, const Identity& expected,
                                      const std::function<bool(const fs::path&)>& verify_vellum) {
    auto out = validate_common(prefix, expected);
    check_installed_ui_mode(prefix, expected, out);
    const auto provenance = read_file(prefix / "sdk-provenance.json");
    require(provenance == serialize_provenance(expected, input_fingerprint(expected)),
            "SDK provenance does not exactly match the requested immutable profile", out);
    if (out.errors.empty() && vellum_mode(expected))
        require(verify_vellum && verify_vellum(prefix),
                "bundled Vellum does not match the pinned SDK archive", out);
    out.ok = out.errors.empty();
    return out;
}

std::string serialize_provenance(const Identity& i, const std::string& fingerprint) {
    using pulp::cli::json_string;
    std::ostringstream out;
    out << "{\n"
        << "  \"schema\": " << json_string(kProvenanceSchema) << ",\n"
        << "  \"kind\": \"development\",\n"
        << "  \"profile\": " << json_string(profile_name_for(i)) << ",\n"
        << "  \"profile_revision\": " << profile_revision_for(i)
        << ",\n"
        // The PULP_PROFILE the configure was pinned to; the staged-install
        // validator proves the cache agrees before this text is written.
        << "  \"build_profile\": " << json_string(kBuildProfile)
        << ",\n"
        // Always false, for every profile. PulpSdkProvenance.cmake fails closed
        // on a development SDK that claims eligibility, and a traced SDK must
        // never be distributable under any circumstances.
        << "  \"distribution_eligible\": false,\n"
        << "  \"sdk_version\": " << json_string(i.sdk_version) << ",\n"
        << "  \"source_git_sha\": " << json_string(i.source_git_sha) << ",\n"
        << "  \"source_git_dirty\": false,\n"
        << "  \"platform\": " << json_string(i.platform) << ",\n"
        << "  \"architectures\": [\"arm64\"],\n"
        << "  \"build_type\": \"Release\",\n"
        << "  \"cmake_version\": " << json_string(i.cmake_version) << ",\n"
        << "  \"generator\": " << json_string(i.generator) << ",\n"
        << "  \"compiler\": " << json_string(i.compiler) << ",\n"
        << "  \"macos_sdk\": " << json_string(i.macos_sdk) << ",\n"
        << "  \"deployment_target\": " << json_string(i.deployment_target)
        << ",\n"
        // `bridge_exec` is always false: every profile configures with
        // PULP_DEV_BRIDGE_EXEC=OFF and the staged-install validator proves it,
        // so a downstream consumer can assert the shell bridge is absent from
        // the archive without opening it. The traced variant adds the one key
        // that distinguishes it, and the Vellum-mode one adds ui_from_vellum.
        // Adding a feature key changes this exact text, which is why each
        // profile revision moved when it arrived.
        << "  \"features\": {\"gpu\": true, \"design_import\": true, "
           "\"webview\": true, \"audio_probes\": false, \"inspector\": false, "
           "\"bridge_exec\": false"
        << (i.profile == Profile::trace ? ", \"tracing\": true" : "")
        // Vellum mode serves the design-import library from Vellum but leaves
        // the pulp-import-design executable unbuilt, so it says so.
        << (vellum_mode(i) ? ", \"ui_from_vellum\": true, \"design_importer_executable\": false"
                           : "")
        << "},\n"
        << "  \"formats\": {\"AU\": true, \"VST3\": true, \"CLAP\": true, "
           "\"Standalone\": true},\n"
        << "  \"dependencies\": {\"skia\": " << json_string(i.skia_identity)
        << ", \"vst3_git_sha\": " << json_string(i.vst3_git_sha)
        << ", \"ausdk_git_sha\": " << json_string(i.ausdk_git_sha);
    if (vellum_mode(i))
        out << ", \"vellum_tag\": " << json_string(i.vellum_tag)
            << ", \"vellum_sdk_digest\": " << json_string(i.vellum_sdk_digest);
    out << "},\n"
        << "  \"input_fingerprint\": " << json_string(fingerprint) << "\n"
        << "}\n";
    return out.str();
}

bool write_file_atomically(const fs::path& destination, const std::string& contents,
                           std::string& error) {
    std::error_code ec;
    fs::create_directories(destination.parent_path(), ec);
    if (ec) {
        error = "could not create provenance directory: " + ec.message();
        return false;
    }
    auto temporary = destination;
    temporary += ".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out || !(out << contents)) {
            error = "could not write temporary provenance file";
            fs::remove(temporary, ec);
            return false;
        }
    }
    fs::rename(temporary, destination, ec);
    if (ec) {
        error = "could not publish provenance file: " + ec.message();
        fs::remove(temporary, ec);
        return false;
    }
    return true;
}

} // namespace pulp::cli::local_sdk
