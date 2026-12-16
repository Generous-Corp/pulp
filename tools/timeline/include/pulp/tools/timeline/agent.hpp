#pragma once

#include <pulp/tools/timeline/writer_profile.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pulp::tools::timeline {

struct OperationResult {
    int exit_code = 0;
    std::string json;

    explicit operator bool() const noexcept {
        return exit_code == 0;
    }
};

/// Converts a UTF-8 text boundary (JSON, MCP, or CLI bytes) to a native path.
std::filesystem::path filesystem_path_from_utf8(std::string_view value);
/// Converts a native path to UTF-8 for JSON and other text output.
std::string filesystem_path_to_utf8(const std::filesystem::path& value);

enum class ProjectSourceKind : std::uint8_t {
    AutoDetect,
    InlineJson,
    File,
};

/// An explicit source for a timeline operation.
///
/// Use `inline_json()` or `file()` when the caller already knows the source
/// kind. `auto_detect()` preserves the command-line convenience of accepting
/// either canonical JSON or a path.
class ProjectSource {
  public:
    static ProjectSource auto_detect(std::string_view value);
    static ProjectSource inline_json(std::string_view json);
    static ProjectSource file(const std::filesystem::path& path);

    ProjectSourceKind kind() const noexcept {
        return kind_;
    }
    std::string_view text() const noexcept {
        return text_;
    }
    const std::filesystem::path& file_path() const noexcept {
        return file_path_;
    }

  private:
    explicit ProjectSource(ProjectSourceKind kind, std::string text);
    explicit ProjectSource(std::filesystem::path path);

    ProjectSourceKind kind_ = ProjectSourceKind::AutoDetect;
    std::string text_;
    std::filesystem::path file_path_;
};

OperationResult project_open(const ProjectSource& project);
/// Applies commands under an explicit writer authority.
///
/// `profile` is required: the authority a transaction is admitted under is a
/// decision each boundary must make and state, so there is no default and no
/// overload that omits it.
OperationResult command_apply(const ProjectSource& project, std::string_view commands,
                              const WriterProfile& profile);
/// Compiles the project and reports every compile refusal as a diagnostic.
/// Exits non-zero when it emits one: a refusal is a validation result, not an
/// internal error, but it is still a failure to validate.
OperationResult validate(const ProjectSource& project, std::uint32_t sample_rate = 48'000);
OperationResult explain(const ProjectSource& project, std::uint32_t sample_rate = 48'000);
/// Offline-renders the root sequence to a WAV file.
///
/// `tail_frames` pads the bounce with that many frames rendered after the
/// transport stops, so a delay, reverb, or release envelope still ringing past
/// the last event is captured rather than cut at it. Zero ends the file exactly
/// at the sequence end, which is what an unflagged render produces.
OperationResult render(const ProjectSource& project, const std::filesystem::path& output,
                       std::uint32_t sample_rate = 48'000, std::uint32_t tail_frames = 0);

struct BounceOptions {
    std::uint32_t sample_rate = 48'000;
    std::uint32_t tail_frames = 0;
    std::int64_t start_tick = 0;
    std::optional<std::int64_t> end_tick;
    /// Publish master.wav and track-ID WAVs together at a new directory.
    bool stems = false;
};

OperationResult render(const ProjectSource& project, const std::filesystem::path& output,
                       const BounceOptions& options);

/// Plan a canonical project export without selecting or fabricating an output.
///
/// `format` is `smf` or `dawproject`. Success returns the canonical loss
/// manifest and the exact concept ids that a later publish must accept.
OperationResult plan_export_project(const ProjectSource& project, std::string_view format);

/// Export a canonical project through the consent-gated interchange planner.
///
/// `format` is `smf` or `dawproject`. SMF publishes a new artifact directory;
/// DAWproject publishes a standard `.dawproject` ZIP file. The output must not
/// exist. Every model concept the selected format loses must be named
/// individually in `accepted_losses`; unknown names and blanket consent are
/// rejected. Publication is atomic and never replaces an existing path.
OperationResult export_project(const ProjectSource& project, std::string_view format,
                               const std::filesystem::path& output_directory,
                               const std::vector<std::string>& accepted_losses);

/// Import a foreign timeline file into a new canonical project directory.
///
/// SMF input is one file. DAWproject input is a standard `.dawproject` ZIP;
/// referenced media entries are sealed and copied into the published directory.
/// `output_directory` must not exist and is published atomically with
/// `project.json` plus any imported media.
OperationResult import_project(const std::filesystem::path& input, std::string_view format,
                               const std::filesystem::path& output_directory);

/// Convenience overloads that auto-detect canonical inline JSON versus a path.
OperationResult project_open(std::string_view project);
OperationResult command_apply(std::string_view project, std::string_view commands,
                              const WriterProfile& profile);
OperationResult validate(std::string_view project, std::uint32_t sample_rate = 48'000);
OperationResult explain(std::string_view project, std::uint32_t sample_rate = 48'000);
OperationResult render(std::string_view project, const std::filesystem::path& output,
                       std::uint32_t sample_rate = 48'000, std::uint32_t tail_frames = 0);
OperationResult schema();

} // namespace pulp::tools::timeline
