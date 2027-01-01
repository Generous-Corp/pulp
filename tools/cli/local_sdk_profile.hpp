// local_sdk_profile.hpp — immutable checkout-backed SDK profile primitives.
#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace pulp::cli::local_sdk {

namespace fs = std::filesystem;

// A profile revision moves whenever the archive contract or the provenance
// text changes (including the lock-bound archive policy), so a prefix built
// under the old contract keeps its own fingerprint instead of being mistaken
// for the new one.
inline constexpr int kForgeProfileRevision = 5;
inline constexpr const char* kForgeProfileName = "forge-dev";

// The tracing profile: the forge-dev feature set plus Perfetto compiled in.
//
// It is a SEPARATE profile rather than a flag on forge-dev because a traced SDK
// is a different binary with a different safety contract — it must never be
// shipped — and because the two must not collide at one prefix. A prefix whose
// name promises tracing while its libraries contain none is the exact failure
// this profile exists to make impossible.
inline constexpr int kTraceProfileRevision = 4;
inline constexpr const char* kTraceProfileName = "trace";

// The Vellum-mode profile: the forge-dev feature set with Pulp's UI target
// names served from the pulp.lock-pinned Vellum SDK (PULP_UI_FROM_VELLUM_IN_TREE).
// A separate profile, like trace, because it links different UI
// libraries and must never share a prefix with forge-dev. The pinned Vellum is
// part of its identity and its provenance.
inline constexpr int kForgeVellumProfileRevision = 1;
inline constexpr const char* kForgeVellumProfileName = "forge-dev-vellum";
inline constexpr const char* kProvenanceSchema = "pulp.sdk-provenance.v1";
// Every profile is a development SDK: they keep design import and the GPU on
// and are never distributable, so they configure under the dev profile and say
// so, rather than borrowing the release profile's enforced set.
inline constexpr const char* kBuildProfile = "dev";

enum class Profile {
    forge_dev,
    // Perfetto tracing compiled in.
    trace,
    // Pulp's UI served from the pinned Vellum SDK.
    forge_dev_vellum,
};

const char* profile_name(Profile profile);

struct Identity {
    // Part of the identity, not a side channel: each profile changes the
    // compiled output, so it must change the content-addressed prefix too, or
    // two profiles would land on the same path.
    Profile profile = Profile::forge_dev;
    std::string sdk_version;
    std::string source_git_sha;
    std::string platform;
    std::string cmake_version;
    std::string generator;
    std::string compiler;
    std::string macos_sdk;
    std::string deployment_target;
    std::string skia_identity;
    std::string vst3_git_sha;
    std::string ausdk_git_sha;
    // pulp.lock's pinned Vellum release. Set, and part of the fingerprint, only
    // for the forge-dev-vellum profile.
    std::string vellum_tag;
    std::string vellum_sdk_digest;
};

bool operator==(const Identity& lhs, const Identity& rhs);

struct Paths {
    fs::path install_prefix;
    fs::path build_dir;
    std::string input_fingerprint;
};

struct Validation {
    bool ok = false;
    std::vector<std::string> errors;
};

struct InstallRequest {
    bool ok = false;
    bool from_local = false;
    bool print_path = false;
    bool version_explicit = false;
    std::string version;
    std::string profile;
    std::string error;
};

enum class ArchiveSliceAction {
    Keep,
    ThinToArm64,
    Reject,
};

InstallRequest parse_install_arguments(const std::vector<std::string>& args,
                                       const std::string& default_version);
// Only archives of WebAssembly objects in the locked Vellum web directory
// may skip the native check. Staging must also match the pinned release bytes.
bool is_pinned_vellum_web_archive(const fs::path& prefix, const fs::path& relative_archive,
                                  const Identity& identity);
// Prebuilt Skia/Dawn archives are copied from a locked provider asset. They
// still need an arm64 slice, but changing their bytes invalidates that lock.
ArchiveSliceAction archive_slice_action(const fs::path& relative_archive,
                                        const std::string& lipo_architectures);
// Whether a profile's install is bound by the agent-capability handoff, which
// hashes bin/pulp-import-design. The Vellum UI mode leaves that executable
// unbuilt (it includes Pulp's own view headers), so that profile publishes
// without a handoff and its provenance says the importer is absent.
// Temporary: pulp#13362 makes the handoff mode-aware (importer null, agent
// capabilities still bound). Once it lands, this profile stamps that handoff
// like the others, sdk_capability_handoff.py's development profile list gains
// forge-dev-vellum, and this exemption is removed.
bool requires_capability_handoff(Profile profile);

// The directory under `sdk-dev/` (and `sdk-build-dev/`) a profile installs
// into. Profiles never share one, so none can serve another's archives.
std::string profile_root(Profile profile);
std::string input_fingerprint(const Identity& identity);
Paths profile_paths(const fs::path& pulp_home, const Identity& identity);
/// `node_runtime`, when present, is staged beside `pulp-import-design` as the
/// interpreter for the browser-capture scripts. Without it the SDK ships those
/// scripts with nothing to run them, and a Forge configure against it fails on
/// the missing payload rather than degrading.
std::vector<std::string> configure_arguments(const fs::path& source, const fs::path& build,
                                             const fs::path& install_prefix,
                                             const Identity& identity,
                                             const std::optional<fs::path>& node_runtime);
std::map<std::string, std::string> parse_cmake_cache(const fs::path& cache_path);
Validation validate_staged_install(const fs::path& prefix, const fs::path& build_dir,
                                   const Identity& expected, const fs::path& expected_skia_dir);
// Vellum prefixes need a successful comparison to the locked tree even on
// reuse. No other profile runs the verifier.
Validation
validate_published_install(const fs::path& prefix, const Identity& expected,
                           const std::function<bool(const fs::path&)>& verify_vellum = {});
std::string serialize_provenance(const Identity& identity, const std::string& fingerprint);
bool write_file_atomically(const fs::path& destination, const std::string& contents,
                           std::string& error);

} // namespace pulp::cli::local_sdk
