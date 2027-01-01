// local_sdk_install.cpp — local dev SDK build, validation, and atomic publish.

#include "local_sdk_install.hpp"

#include "cli_common.hpp"
#include "local_sdk_profile.hpp"
#include "shell_quote.hpp"
#include "tartci_lease.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {

namespace local_sdk = pulp::cli::local_sdk;

std::string capture_command_text(const std::string& command) {
#if defined(_WIN32)
    FILE* pipe = _popen(command.c_str(), "r");
#else
    FILE* pipe = popen(command.c_str(), "r");
#endif
    if (!pipe)
        return {};
    std::string output;
    char buffer[4096];
    while (size_t count = fread(buffer, 1, sizeof(buffer), pipe))
        output.append(buffer, count);
#if defined(_WIN32)
    const int rc = _pclose(pipe);
#else
    const int rc = pclose(pipe);
#endif
    if (rc != 0)
        return {};
    return trim(output);
}

std::string git_output(const fs::path& checkout, const std::string& args) {
    return capture_command_text("git -C " + shell_quote(checkout) + " " + args + " 2>/dev/null");
}

bool git_checkout_clean(const fs::path& checkout, bool& query_ok) {
    constexpr const char* marker = "__PULP_GIT_STATUS_OK__";
    auto output = capture_command_text("git -C " + shell_quote(checkout) +
                                       " status --porcelain --untracked-files=all 2>/dev/null"
                                       " && printf '\\n" +
                                       marker + "\\n'");
    const auto marker_pos = output.rfind(marker);
    query_ok = marker_pos != std::string::npos && trim(output.substr(marker_pos)) == marker;
    if (!query_ok)
        return false;
    return trim(output.substr(0, marker_pos)).empty();
}

std::string first_line(std::string value) {
    const auto newline = value.find('\n');
    if (newline != std::string::npos)
        value.resize(newline);
    return trim(value);
}

std::string read_trimmed_file(const fs::path& path) {
    std::ifstream in(path);
    if (!in)
        return {};
    std::string value{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    return trim(value);
}

std::string macos_floor_from_manifest(const fs::path& repo_root) {
    const auto text = read_trimmed_file(repo_root / "tools" / "deps" / "min_os.json");
    const auto platform = text.find("\"macos-arm64\"");
    if (platform == std::string::npos)
        return {};
    const auto floor = text.find("\"floor\"", platform);
    const auto colon = text.find(':', floor);
    const auto quote = text.find('"', colon);
    const auto end = text.find('"', quote + 1);
    if (floor == std::string::npos || colon == std::string::npos || quote == std::string::npos ||
        end == std::string::npos)
        return {};
    return text.substr(quote + 1, end - quote - 1);
}

std::string dependency_git_sha(const fs::path& repo_root, const char* relative) {
    auto path = repo_root / relative;
    if (!fs::exists(path))
        return {};
    bool query_ok = false;
    if (!git_checkout_clean(path, query_ok) || !query_ok)
        return {};
    return git_output(path, "rev-parse HEAD");
}

class ScopedGitSnapshot {
public:
    ScopedGitSnapshot(fs::path source_checkout, fs::path snapshot_path)
        : source_checkout_(std::move(source_checkout)), snapshot_path_(std::move(snapshot_path)) {}

    bool create(const std::string& source_git_sha, std::string& error) {
        std::error_code ec;
        fs::create_directories(snapshot_path_.parent_path(), ec);
        if (ec) {
            error = "could not create SDK source-snapshot parent: " + ec.message();
            return false;
        }
        fs::remove_all(snapshot_path_, ec);
        const auto command =
            "git clone --shared --no-checkout --quiet " + shell_quote(source_checkout_) + " " +
            shell_quote(snapshot_path_) + " && git -C " + shell_quote(snapshot_path_) +
            " checkout --detach --quiet " + shell_quote(source_git_sha);
        if (run_with_spinner(command, "Creating immutable Pulp source snapshot") != 0) {
            fs::remove_all(snapshot_path_, ec);
            error = "could not create detached source snapshot clone at " + snapshot_path_.string();
            return false;
        }
        active_ = true;
        return true;
    }

    ~ScopedGitSnapshot() {
        if (!active_)
            return;
        std::error_code ec;
        fs::remove_all(snapshot_path_, ec);
        if (ec)
            std::cerr << "Warning: could not remove temporary SDK source snapshot "
                      << snapshot_path_.string() << ": " << ec.message() << "\n";
    }

    const fs::path& path() const { return snapshot_path_; }

    ScopedGitSnapshot(const ScopedGitSnapshot&) = delete;
    ScopedGitSnapshot& operator=(const ScopedGitSnapshot&) = delete;

private:
    fs::path source_checkout_;
    fs::path snapshot_path_;
    bool active_ = false;
};

local_sdk::Identity collect_identity(const fs::path& repo_root, const std::string& version) {
    local_sdk::Identity identity;
    identity.sdk_version = version;
    identity.source_git_sha = git_output(repo_root, "rev-parse HEAD");
    identity.platform = detect_platform();
    identity.cmake_version = first_line(capture_command_text("cmake --version 2>/dev/null"));
    identity.generator = capture_command_text(
        "command -v ninja >/dev/null 2>&1 && printf Ninja || printf 'Unix Makefiles'");
    identity.compiler = first_line(capture_command_text("/usr/bin/clang++ --version 2>/dev/null"));
    identity.macos_sdk = capture_command_text("xcrun --sdk macosx --show-sdk-version 2>/dev/null");
    identity.deployment_target = macos_floor_from_manifest(repo_root);
    identity.skia_identity =
        read_trimmed_file(repo_root / "external" / "skia-build" / ".skia-asset-sha256");
    identity.vst3_git_sha = dependency_git_sha(repo_root, "external/vst3sdk");
    identity.ausdk_git_sha = dependency_git_sha(repo_root, "external/AudioUnitSDK");
    return identity;
}

bool identity_complete(const local_sdk::Identity& identity, std::string& error) {
    const std::pair<const char*, const std::string*> required[] = {
        {"source Git SHA", &identity.source_git_sha},
        {"platform", &identity.platform},
        {"CMake version", &identity.cmake_version},
        {"CMake generator", &identity.generator},
        {"Apple compiler", &identity.compiler},
        {"macOS SDK", &identity.macos_sdk},
        {"macOS deployment target", &identity.deployment_target},
        {"Skia identity", &identity.skia_identity},
        {"VST3 SDK Git SHA", &identity.vst3_git_sha},
        {"AudioUnitSDK Git SHA", &identity.ausdk_git_sha},
    };
    for (const auto& [name, value] : required) {
        if (value->empty()) {
            error = std::string("could not resolve ") + name;
            return false;
        }
    }
    if (identity.profile == local_sdk::Profile::forge_dev_vellum &&
        (identity.vellum_tag.empty() || identity.vellum_sdk_digest.empty())) {
        error = "could not resolve pulp.lock's pinned Vellum release";
        return false;
    }
    if (identity.platform != "darwin-arm64") {
        error = "local dev SDK profiles are supported only by the Apple Silicon CLI";
        return false;
    }
    return true;
}

std::string command_from_args(const std::vector<std::string>& args) {
    std::string command;
    for (const auto& arg : args) {
        if (!command.empty())
            command += " ";
        command += shell_quote(arg);
    }
    return command;
}

// pulp.lock's pinned Vellum release, read from the immutable snapshot. Empty
// fields when the lock names none; identity_complete refuses that for the
// Vellum-mode profile.
void read_locked_vellum(const fs::path& snapshot, local_sdk::Identity& identity) {
    const auto lock = snapshot / "pulp.lock";
    const auto text = capture_command_text(
        "python3 -I -c 'import json,sys; data=json.load(open(sys.argv[1])); v=data[\"vellum\"]; "
        "digest=v[\"sdk\"][sys.argv[2]][\"digest\"] if data[\"schema\"] == \"pulp.lock.v2\" "
        "else v[\"sdk_digest\"] if data[\"schema\"] == \"pulp.lock.v1\" and sys.argv[2] == "
        "\"darwin-arm64\" "
        "else None; print(v[\"tag\"], digest) if digest else None' " +
        shell_quote(lock) + " " + shell_quote(identity.platform) + " 2>/dev/null");
    const auto space = text.find(' ');
    if (space == std::string::npos)
        return;
    identity.vellum_tag = text.substr(0, space);
    identity.vellum_sdk_digest = trim(text.substr(space + 1));
}

fs::path vellum_archive_cache() {
    if (const char* cache = std::getenv("PULP_VELLUM_SDK_CACHE"); cache != nullptr && *cache)
        return cache;
    const char* home = std::getenv("HOME");
    return home ? fs::path(home) / ".cache" / "pulp" / "vellum-sdk" : fs::path{};
}

// Only a new staging directory may be populated. Reuse and publication
// races must check the existing tree without writing to it.
bool stage_pinned_vellum(const fs::path& snapshot, const fs::path& prefix,
                         const local_sdk::Identity& identity) {
    const auto cache = vellum_archive_cache();
    if (cache.empty()) {
        std::cerr << "Error: no Vellum archive cache (set HOME or PULP_VELLUM_SDK_CACHE).\n";
        return false;
    }
    const auto lock = snapshot / "pulp.lock";
    const std::vector<std::string> bundle{
        "python3",
        (snapshot / "tools" / "scripts" / "bundle_vellum_sdk.py").string(),
        "--lock",
        lock.string(),
        "--prefix",
        prefix.string(),
        "--platform",
        identity.platform,
        "--archive-dir",
        cache.string(),
        "--fetch",
        "--integrations",
        (snapshot / "integrations").string()};
    if (run_with_spinner(command_from_args(bundle), "Staging pinned Vellum integrations") != 0) {
        std::cerr << "Error: could not stage the pinned Vellum integrations.\n";
        return false;
    }
    return true;
}

bool verify_pinned_vellum(const fs::path& snapshot, const fs::path& prefix,
                          const local_sdk::Identity& identity) {
    const auto cache = vellum_archive_cache();
    if (cache.empty()) {
        std::cerr << "Error: no Vellum archive cache (set HOME or PULP_VELLUM_SDK_CACHE).\n";
        return false;
    }
    auto version = identity.vellum_tag;
    if (!version.empty() && version.front() == 'v')
        version.erase(version.begin());
    const auto archive = cache / ("vellum-sdk-" + version + "-" + identity.platform + ".tar.gz");
    std::error_code ec;
    if (!fs::is_regular_file(archive, ec)) {
        std::cerr << "Error: restore the pinned Vellum archive for verification: "
                  << archive.string() << "\n";
        return false;
    }
    const auto lock = snapshot / "pulp.lock";
    const std::vector<std::string> check{
        "python3",
        (snapshot / "tools" / "scripts" / "check_vellum_sdk_staging.py").string(),
        prefix.string(),
        "--lock",
        lock.string(),
        "--expect-ui-from-vellum",
        "ON",
        "--archive",
        archive.string()};
    if (run_with_spinner(command_from_args(check), "Verifying the bundled Vellum is pinned") != 0) {
        std::cerr << "Error: the SDK's bundled Vellum is not pulp.lock's pinned release.\n";
        return false;
    }
    return true;
}

void print_validation_errors(const local_sdk::Validation& validation, const std::string& heading) {
    std::cerr << "Error: " << heading << ":\n";
    for (const auto& error : validation.errors)
        std::cerr << "  - " << error << "\n";
}

bool normalize_installed_archives_for_arm64(const fs::path& prefix,
                                            const local_sdk::Identity& identity,
                                            std::string& error) {
    std::size_t checked = 0;
    for (const auto& entry : fs::recursive_directory_iterator(prefix)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".a")
            continue;
        const auto relative = entry.path().lexically_relative(prefix);
        // lipo reports valid Wasm objects as an empty archive. Leave these
        // files to stage_and_verify_pinned_vellum's mandatory byte comparison.
        if (local_sdk::is_pinned_vellum_web_archive(prefix, relative, identity))
            continue;
        ++checked;
        const auto archs =
            capture_command_text("xcrun lipo -archs " + shell_quote(entry.path()) + " 2>/dev/null");
        switch (local_sdk::archive_slice_action(relative, archs)) {
        case local_sdk::ArchiveSliceAction::Keep:
            break;
        case local_sdk::ArchiveSliceAction::Reject:
            error = relative.string() + " has architectures `" +
                    (archs.empty() ? "unknown" : archs) + "` with no arm64 slice";
            return false;
        case local_sdk::ArchiveSliceAction::ThinToArm64: {
            auto thin = entry.path();
            thin += ".pulp-arm64-thin";
            std::error_code ec;
            fs::remove(thin, ec);
            const auto command = "xcrun lipo " + shell_quote(entry.path()) +
                                 " -thin arm64 -output " + shell_quote(thin);
            if (capture_command_text(command + " && printf arm64") != "arm64" ||
                capture_command_text("xcrun lipo -archs " + shell_quote(thin) + " 2>/dev/null") !=
                    "arm64") {
                fs::remove(thin, ec);
                error = "could not thin " + entry.path().filename().string() + " to arm64";
                return false;
            }
            std::error_code copy_error;
            fs::copy_file(thin, entry.path(), fs::copy_options::overwrite_existing, copy_error);
            fs::remove(thin, ec);
            if (copy_error) {
                error = "could not publish thinned " + entry.path().filename().string() + ": " +
                        copy_error.message();
                return false;
            }
            break;
        }
        }
    }
    if (checked == 0) {
        error = "no installed static libraries were found";
        return false;
    }
    return true;
}

void remove_staging(const fs::path& prefix, const fs::path& build) {
    std::error_code ignored;
    fs::remove_all(prefix, ignored);
    fs::remove_all(build, ignored);
}

} // namespace

fs::path ensure_dev_profile_sdk(const fs::path& repo_root, local_sdk::Profile selected) {
    // `profile` names the lane in every diagnostic below. The profiles share
    // this entire flow deliberately: each gets the same clean-snapshot
    // requirement, the same identity capture, and the same
    // stage -> validate -> publish-by-rename discipline as forge-dev. The only
    // differences are their CMake flags, a separate prefix root, and the extra
    // evidence (Perfetto, or the pinned Vellum) checked before publishing.
    const std::string profile = local_sdk::profile_name(selected);
    const std::string profile_root = local_sdk::profile_root(selected);
    const bool vellum = selected == local_sdk::Profile::forge_dev_vellum;
#if !defined(__APPLE__) || !(defined(__aarch64__) || defined(__arm64__))
    (void)repo_root;
    (void)selected;
    std::cerr << "Error: the " << profile << " SDK profile requires Apple Silicon macOS.\n";
    return {};
#else
    if (repo_root.empty() || pulp_home().empty()) {
        std::cerr << "Error: " << profile << " requires a Pulp checkout and PULP_HOME.\n";
        return {};
    }

    std::error_code ec;
    auto home = fs::absolute(pulp_home(), ec).lexically_normal();
    if (ec || !home.is_absolute()) {
        std::cerr << "Error: " << profile << " requires an absolute PULP_HOME: " << ec.message()
                  << "\n";
        return {};
    }

    bool status_ok = false;
    if (!git_checkout_clean(repo_root, status_ok) || !status_ok) {
        std::cerr << "Error: " << profile
                  << " requires a completely clean committed checkout "
                     "(including no untracked files).\n";
        return {};
    }

    const auto resolved_sha = git_output(repo_root, "rev-parse HEAD");
    if (resolved_sha.empty()) {
        std::cerr << "Error: could not resolve the checkout HEAD for " << profile << ".\n";
        return {};
    }

    const auto unique = std::to_string(getpid());
    const auto snapshot_path =
        home / "sdk-source-dev" / profile_root / resolved_sha / (".snapshot-" + unique);
    ScopedGitSnapshot snapshot(repo_root, snapshot_path);
    std::string snapshot_error;
    if (!snapshot.create(resolved_sha, snapshot_error)) {
        std::cerr << "Error: " << snapshot_error << "\n";
        return {};
    }

    // Local SDK builds consume the same Vellum identity as release builds.
    // Validate the committed lock before any expensive dependency preparation;
    // a malformed or partially edited lock must never produce an SDK.
    const auto lock_check = snapshot.path() / "tools" / "deps" / "pulp_lock.py";
    if (!fs::is_regular_file(lock_check) ||
        run_with_spinner("python3 " + shell_quote(lock_check.string()), "Validating pulp.lock") !=
            0) {
        std::cerr << "Error: pulp.lock validation failed; refusing local SDK install.\n";
        return {};
    }

    if (ensure_checkout_dependencies(snapshot.path()) != 0)
        return {};
    const auto skia_fetch = snapshot.path() / "tools" / "scripts" / "fetch_skia_for_release.py";
    if (!fs::is_regular_file(skia_fetch) ||
        run_with_spinner("cd " + shell_quote(snapshot.path()) +
                             " && env -u SKIA_DIR -u PULP_USE_BAKED_SKIA python3 " +
                             shell_quote(skia_fetch) + " darwin-arm64",
                         "Preparing pinned arm64 Skia") != 0) {
        std::cerr << "Error: could not prepare the pinned arm64 Skia toolchain.\n";
        return {};
    }

    // Dependency preparation may populate ignored caches, but it must never
    // mutate source content behind the identity we are about to publish.
    if (!git_checkout_clean(snapshot.path(), status_ok) || !status_ok) {
        std::cerr << "Error: immutable source snapshot changed while preparing SDK dependencies.\n";
        return {};
    }

    const auto version = read_project_cmake_version(snapshot.path());
    if (version.empty()) {
        std::cerr << "Error: could not resolve PROJECT_VERSION from the source snapshot.\n";
        return {};
    }
    auto identity = collect_identity(snapshot.path(), version);
    identity.profile = selected;
    if (vellum)
        read_locked_vellum(snapshot.path(), identity);
    std::string identity_error;
    if (!identity_complete(identity, identity_error)) {
        std::cerr << "Error: " << identity_error << ".\n";
        return {};
    }
    const auto paths = local_sdk::profile_paths(home, identity);
    const auto validate_prefix = [&](const fs::path& prefix) {
        return local_sdk::validate_published_install(
            prefix, identity, [&](const fs::path& installed) {
                return verify_pinned_vellum(snapshot.path(), installed, identity);
            });
    };
    const auto capability_handoff = [&](const fs::path& prefix, bool stamp) {
        // Profiles without an importer still require the pinned-tree check above.
        if (!local_sdk::requires_capability_handoff(identity.profile))
            return true;
        const auto script = snapshot.path() / "tools/scripts/sdk_capability_handoff.py";
        if (!fs::is_regular_file(script)) {
            std::cerr << "Error: development SDK capability handoff tool is missing.\n";
            return false;
        }
        const std::vector<std::string> command{"python3",
                                               script.string(),
                                               stamp ? "stamp-dev" : "verify-dev",
                                               "--prefix",
                                               prefix.string(),
                                               "--source-dir",
                                               snapshot.path().string(),
                                               "--source-sha",
                                               identity.source_git_sha,
                                               "--platform",
                                               identity.platform};
        return run_with_spinner(command_from_args(command),
                                stamp ? "Creating development SDK capability handoff"
                                      : "Verifying development SDK capability handoff") == 0;
    };

    if (fs::exists(paths.install_prefix)) {
        const auto existing = validate_prefix(paths.install_prefix);
        if (existing.ok && capability_handoff(paths.install_prefix, false))
            return paths.install_prefix;
        if (!existing.ok)
            print_validation_errors(existing, "existing " + profile + " SDK is invalid");
        std::cerr << "Refusing to overwrite immutable SDK prefix " << paths.install_prefix.string()
                  << "\n";
        return {};
    }

    fs::create_directories(paths.install_prefix.parent_path(), ec);
    if (ec) {
        std::cerr << "Error: could not create " << profile << " SDK parent: " << ec.message()
                  << "\n";
        return {};
    }

    const auto staging_prefix =
        paths.install_prefix.parent_path() / (".staging-" + paths.input_fingerprint + "-" + unique);
    const auto active_build_dir = paths.build_dir / (".staging-" + unique);
    fs::remove_all(staging_prefix, ec);
    fs::create_directories(paths.build_dir, ec);
    if (ec) {
        std::cerr << "Error: could not create " << profile << " build root: " << ec.message()
                  << "\n";
        return {};
    }

    // Design import stages a self-contained Node runtime beside
    // `pulp-import-design` to interpret its browser-capture scripts. Without
    // it the SDK ships those scripts with no interpreter, and a Forge
    // configure against this SDK fails outright on the missing payload — which
    // makes the documented local-iteration path unusable rather than merely
    // degraded. The release lane prepares the same pinned runtime through the
    // same script, so a development SDK gets the same bytes.
    std::optional<fs::path> node_runtime;
    if (const char* provided = std::getenv("PULP_NODE_RUNTIME_EXECUTABLE");
        provided != nullptr && *provided != '\0') {
        node_runtime = fs::path(provided);
        if (!fs::exists(*node_runtime)) {
            std::cerr << "Error: PULP_NODE_RUNTIME_EXECUTABLE does not exist: "
                      << node_runtime->string() << "\n";
            remove_staging(staging_prefix, active_build_dir);
            return {};
        }
    } else {
        const fs::path script = snapshot.path() / "tools" / "scripts" / "prepare_node_runtime.py";
        const fs::path output = active_build_dir / "node-runtime" / "node";
        if (!fs::exists(output)) {
            fs::create_directories(output.parent_path(), ec);
            const std::string command = "python3 " + shell_quote(script.string()) + " --platform " +
                                        shell_quote(identity.platform) + " --output " +
                                        shell_quote(output.string());
            if (run_with_spinner(command, "Preparing pinned Node runtime") != 0) {
                std::cerr << "Error: could not prepare the pinned Node runtime for "
                          << identity.platform << ".\n"
                          << "       Set PULP_NODE_RUNTIME_EXECUTABLE to a self-contained Node "
                             "binary to skip the download.\n";
                remove_staging(staging_prefix, active_build_dir);
                return {};
            }
        }
        node_runtime = output;
    }

    auto configure_args = local_sdk::configure_arguments(snapshot.path(), active_build_dir,
                                                         staging_prefix, identity, node_runtime);
    configure_args.insert(configure_args.begin() + 1, {"-G", identity.generator});
    // A Vellum named by the caller's environment (CMAKE_PREFIX_PATH, Vellum_DIR)
    // outranks the pinned release in PulpVellumResolve.cmake, and PULP_UI=none
    // turns the integrations off. Neither may decide what this profile builds.
    if (vellum)
        configure_args.insert(configure_args.begin(),
                              {"env", "-u", "CMAKE_PREFIX_PATH", "-u", "Vellum_DIR", "-u",
                               "PULP_UI", "-u", "PULP_VELLUM"});
    if (run_with_spinner(command_from_args(configure_args), "Configuring " + profile + " SDK") !=
        0) {
        remove_staging(staging_prefix, active_build_dir);
        return {};
    }

    if (run_governed_cmake_build(repo_root, active_build_dir, {"--target", "install"},
                                 "sdk-" + profile, GovernedBuildOutput::Spinner,
                                 "Building " + profile + " SDK",
                                 "Error: could not acquire build capacity: ") != 0) {
        remove_staging(staging_prefix, active_build_dir);
        return {};
    }

    auto post_build_identity = collect_identity(snapshot.path(), version);
    post_build_identity.profile = selected;
    if (vellum)
        read_locked_vellum(snapshot.path(), post_build_identity);
    if (!git_checkout_clean(snapshot.path(), status_ok) || !status_ok ||
        !(post_build_identity == identity)) {
        std::cerr << "Error: immutable source/dependency identity changed during the SDK build.\n";
        remove_staging(staging_prefix, active_build_dir);
        return {};
    }

    const auto staged = local_sdk::validate_staged_install(
        staging_prefix, active_build_dir, identity,
        snapshot.path() / "external" / "skia-build");
    if (!staged.ok) {
        // For the traced profile this is the check that makes a mislabeled SDK
        // impossible: no Perfetto in the installed archive means no publish, so
        // the prefix a developer points at can never promise tracing it lacks.
        print_validation_errors(staged, "staged " + profile + " SDK failed validation");
        remove_staging(staging_prefix, active_build_dir);
        return {};
    }
    std::string architecture_error;
    if (!normalize_installed_archives_for_arm64(staging_prefix, identity, architecture_error)) {
        std::cerr << "Error: staged " << profile << " SDK could not be normalized to arm64: "
                  << architecture_error
                  << "\n";
        remove_staging(staging_prefix, active_build_dir);
        return {};
    }

    if (vellum && !stage_pinned_vellum(snapshot.path(), staging_prefix, identity)) {
        remove_staging(staging_prefix, active_build_dir);
        return {};
    }

    std::string provenance_error;
    if (!local_sdk::write_file_atomically(
            staging_prefix / "sdk-provenance.json",
            local_sdk::serialize_provenance(identity, paths.input_fingerprint), provenance_error)) {
        std::cerr << "Error: " << provenance_error << "\n";
        remove_staging(staging_prefix, active_build_dir);
        return {};
    }
    // The capability handoff binds the installed importer and catalog while the
    // separate provenance marker continues to identify a development-only SDK.
    // The lambda returns true without one for a profile that ships no importer.
    if (!capability_handoff(staging_prefix, true)) {
        remove_staging(staging_prefix, active_build_dir);
        return {};
    }
    const auto published = validate_prefix(staging_prefix);
    if (!published.ok) {
        print_validation_errors(published, profile + " SDK failed validation");
        remove_staging(staging_prefix, active_build_dir);
        return {};
    }

    fs::rename(staging_prefix, paths.install_prefix, ec);
    if (ec) {
        if (fs::exists(paths.install_prefix) && validate_prefix(paths.install_prefix).ok &&
            capability_handoff(paths.install_prefix, false)) {
            remove_staging(staging_prefix, active_build_dir);
            return paths.install_prefix;
        }
        std::cerr << "Error: could not atomically publish " << profile
                  << " SDK: " << ec.message() << "\n";
        remove_staging(staging_prefix, active_build_dir);
        return {};
    }
    fs::remove_all(active_build_dir, ec);
    return paths.install_prefix;
#endif
}

fs::path ensure_forge_dev_sdk(const fs::path& repo_root) {
    return ensure_dev_profile_sdk(repo_root, local_sdk::Profile::forge_dev);
}

fs::path ensure_trace_sdk(const fs::path& repo_root) {
    return ensure_dev_profile_sdk(repo_root, local_sdk::Profile::trace);
}

fs::path ensure_forge_vellum_sdk(const fs::path& repo_root) {
    return ensure_dev_profile_sdk(repo_root, local_sdk::Profile::forge_dev_vellum);
}
