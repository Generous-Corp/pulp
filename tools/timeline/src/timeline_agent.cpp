#include <pulp/tools/timeline/agent.hpp>
#include <pulp/tools/timeline/writer_profile.hpp>

#include "timeline_agent_internal.hpp"

#include <pulp/playback/production_class.hpp>
#include <pulp/timeline/document_session.hpp>
#include <pulp/timeline/production_mode.hpp>
#include <pulp/timeline/schema_json.hpp>
#include <pulp/timeline/schema_codegen.hpp>
#include <pulp/timeline/serialize.hpp>

#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <utility>

namespace pulp::tools::timeline {

std::filesystem::path filesystem_path_from_utf8(std::string_view value) {
    std::u8string utf8(value.size(), u8'\0');
    if (!value.empty())
        std::memcpy(utf8.data(), value.data(), value.size());
    return std::filesystem::path(utf8);
}

std::string filesystem_path_to_utf8(const std::filesystem::path& value) {
    const auto utf8 = value.u8string();
    std::string result{reinterpret_cast<const char*>(utf8.data()), utf8.size()};
    if (!pulp::timeline::is_valid_utf8(result))
        throw std::invalid_argument("native path cannot be represented as UTF-8");
    return result;
}

namespace {

std::string error_json(std::string_view stage, std::string_view message,
                       std::string_view path = {}) {
    std::string result = "{\"error\":{\"message\":";
    result += pulp::timeline::quote_json_string(message);
    if (!path.empty()) {
        result += ",\"path\":";
        result += pulp::timeline::quote_json_string(path);
    }
    result += ",\"stage\":";
    result += pulp::timeline::quote_json_string(stage);
    result += "},\"ok\":false}";
    return result;
}

/// Stable wire names for the program compiler's refusal vocabulary.
///
/// The enum is appended to whenever a new refusal is defined, so its numeric
/// value is not a contract anyone outside the process may key off. The switch
/// deliberately carries no `default`, which turns a newly added enumerator into
/// a compiler diagnostic here rather than into a diagnostic that silently
/// reports the wrong name to a caller.
std::string_view compile_error_code_name(playback::CompileErrorCode code) noexcept {
    switch (code) {
    case playback::CompileErrorCode::InvalidRequest:
        return "InvalidRequest";
    case playback::CompileErrorCode::StaleRevision:
        return "StaleRevision";
    case playback::CompileErrorCode::ExecutorUnavailable:
        return "ExecutorUnavailable";
    case playback::CompileErrorCode::InvalidStructure:
        return "InvalidStructure";
    case playback::CompileErrorCode::GenerationExhausted:
        return "GenerationExhausted";
    case playback::CompileErrorCode::CompilerAlreadyBound:
        return "CompilerAlreadyBound";
    case playback::CompileErrorCode::AudioProgramInvalid:
        return "AudioProgramInvalid";
    case playback::CompileErrorCode::AutomationProgramInvalid:
        return "AutomationProgramInvalid";
    case playback::CompileErrorCode::ExpansionBudgetExceeded:
        return "ExpansionBudgetExceeded";
    case playback::CompileErrorCode::NoteProgramCapacityExceeded:
        return "NoteProgramCapacityExceeded";
    case playback::CompileErrorCode::OfflineStretchFailed:
        return "OfflineStretchFailed";
    case playback::CompileErrorCode::TrimmedMidiLaneUnsupported:
        return "TrimmedMidiLaneUnsupported";
    case playback::CompileErrorCode::MidiExpressionLaneUnsupported:
        return "MidiExpressionLaneUnsupported";
    case playback::CompileErrorCode::MidiExpressionLaneBudgetExceeded:
        return "MidiExpressionLaneBudgetExceeded";
    case playback::CompileErrorCode::TrimmedGrooveUnsupported:
        return "TrimmedGrooveUnsupported";
    case playback::CompileErrorCode::UnresolvedRegisteredContent:
        return "UnresolvedRegisteredContent";
    case playback::CompileErrorCode::RegisteredContentCompileFailed:
        return "RegisteredContentCompileFailed";
    case playback::CompileErrorCode::RegisteredContentFragmentQuotaExceeded:
        return "RegisteredContentFragmentQuotaExceeded";
    case playback::CompileErrorCode::NestedMixerPanUnsupported:
        return "NestedMixerPanUnsupported";
    case playback::CompileErrorCode::NestedMixerAudibilityUnsupported:
        return "NestedMixerAudibilityUnsupported";
    case playback::CompileErrorCode::NestedGainSinkUnsupported:
        return "NestedGainSinkUnsupported";
    case playback::CompileErrorCode::NestedPlacementFadeUnsupported:
        return "NestedPlacementFadeUnsupported";
    case playback::CompileErrorCode::NestedFrozenTrackUnsupported:
        return "NestedFrozenTrackUnsupported";
    case playback::CompileErrorCode::NestedActiveTakeUnsupported:
        return "NestedActiveTakeUnsupported";
    case playback::CompileErrorCode::NestedDeviceChainUnsupported:
        return "NestedDeviceChainUnsupported";
    case playback::CompileErrorCode::NestedAutomationPanUnsupported:
        return "NestedAutomationPanUnsupported";
    case playback::CompileErrorCode::NestedAutomationGainEventLeafUnsupported:
        return "NestedAutomationGainEventLeafUnsupported";
    case playback::CompileErrorCode::NestedAutomationGainMediaUnsupported:
        return "NestedAutomationGainMediaUnsupported";
    case playback::CompileErrorCode::NestedConformedTrimUnsupported:
        return "NestedConformedTrimUnsupported";
    case playback::CompileErrorCode::NestedAbsoluteChildUnsupported:
        return "NestedAbsoluteChildUnsupported";
    }
    return "InvalidRequest";
}

/// Emits an id as a quoted decimal string so a 64-bit value survives a JSON
/// reader that stores every bare number as a double, and `null` when the
/// refusal names no single item.
std::string diagnostic_id_json(pulp::timeline::ItemId id) {
    if (!id.valid())
        return "null";
    return pulp::timeline::quote_json_string(std::to_string(id.value));
}

/// Projects a compile refusal into the `diagnostics` array `validate` has
/// always promised. `code` is the stable string name, never the numeric value;
/// `code_id` accompanies it only as a debugging aid and carries no contract.
std::string validate_diagnostics_json(const playback::CompileError& error) {
    std::string json = "{\"diagnostics\":[{\"actual\":";
    json += std::to_string(error.actual);
    json += ",\"code\":";
    json += pulp::timeline::quote_json_string(compile_error_code_name(error.code));
    json += ",\"code_id\":";
    json += std::to_string(static_cast<unsigned>(error.code));
    json += ",\"item\":";
    json += diagnostic_id_json(error.item);
    json += ",\"limit\":";
    json += std::to_string(error.limit);
    json += ",\"revision\":";
    json += pulp::timeline::quote_json_string(std::to_string(error.revision));
    json += "}],\"ok\":false}";
    return json;
}

} // namespace

OperationResult detail::failure(std::string_view stage, std::string_view message,
                                std::string_view path, int exit_code) {
    return {exit_code, error_json(stage, message, path)};
}

std::string detail::persistence_message(const pulp::timeline::PersistenceError& error) {
    return "timeline persistence error " + std::to_string(static_cast<unsigned>(error.code));
}

using detail::failure;
using detail::persistence_message;

ProjectSource::ProjectSource(ProjectSourceKind kind, std::string text)
    : kind_(kind), text_(std::move(text)) {}

ProjectSource::ProjectSource(std::filesystem::path path)
    : kind_(ProjectSourceKind::File), file_path_(std::move(path)) {}

ProjectSource ProjectSource::auto_detect(std::string_view value) {
    return ProjectSource(ProjectSourceKind::AutoDetect, std::string(value));
}

ProjectSource ProjectSource::inline_json(std::string_view json) {
    return ProjectSource(ProjectSourceKind::InlineJson, std::string(json));
}

ProjectSource ProjectSource::file(const std::filesystem::path& path) {
    return ProjectSource(path);
}

OperationResult project_open(const ProjectSource& project) {
    auto registry = pulp::timeline::make_builtin_timeline_registry();
    if (!registry)
        return failure("registry", "could not construct the built-in schema registry");
    auto loaded = detail::load_project(project, registry.value());
    if (!loaded)
        return failure("open", persistence_message(loaded.error()), loaded.error().path);
    auto serialized = pulp::timeline::serialize_project(loaded.value().value, registry.value());
    if (!serialized)
        return failure("open", persistence_message(serialized.error()), serialized.error().path);
    return {0, "{\"ok\":true,\"project\":" + serialized.value().json + "}"};
}

OperationResult command_apply(const ProjectSource& project, std::string_view commands,
                              const WriterProfile& profile) {
    auto registry = pulp::timeline::make_builtin_timeline_registry();
    if (!registry)
        return failure("registry", "could not construct the built-in schema registry");
    auto loaded = detail::load_project(project, registry.value());
    if (!loaded)
        return failure("open", persistence_message(loaded.error()), loaded.error().path);
    auto decoded = pulp::timeline::deserialize_commands(commands, registry.value());
    if (!decoded)
        return failure("apply", persistence_message(decoded.error()), decoded.error().path, 2);
    auto session = pulp::timeline::DocumentSession::create(std::move(loaded).value().value);
    if (!session)
        return failure("apply", "could not create a document session");
    auto writer = session.value()->register_writer(profile.mask);
    if (!writer)
        return failure("apply", "could not register a document writer");
    pulp::timeline::Transaction transaction;
    transaction.id = writer.value().allocate_transaction_id();
    transaction.expected_revision = session.value()->revision();
    transaction.commands.reserve(decoded.value().size());
    for (auto& command : decoded.value())
        transaction.commands.push_back({writer.value().allocate_command_id(), std::move(command)});
    const auto authorities = capture_command_authorities(transaction);
    auto committed = session.value()->submit(writer.value(), std::move(transaction));
    if (!committed)
        return {1, transaction_refusal_json(committed.error(), "apply", authorities)};
    auto serialized =
        pulp::timeline::serialize_project(*committed.value().snapshot, registry.value());
    if (!serialized)
        return failure("apply", persistence_message(serialized.error()), serialized.error().path);
    return {0, "{\"ok\":true,\"project\":" + serialized.value().json + ",\"revision\":\"" +
                   std::to_string(committed.value().revision.value) +
                   "\",\"writer_profile\":" +
                   pulp::timeline::quote_json_string(writer_profile_name(profile.kind)) + "}"};
}

OperationResult validate(const ProjectSource& project, std::uint32_t sample_rate) {
    if (sample_rate == 0 || sample_rate > timebase::kMaximumCompiledSampleRate)
        return failure("validate", "sample_rate must be between 1 and 768000", {}, 2);
    auto registry = pulp::timeline::make_builtin_timeline_registry();
    if (!registry)
        return failure("registry", "could not construct the built-in schema registry");
    auto loaded = detail::load_project(project, registry.value());
    if (!loaded)
        return failure("open", persistence_message(loaded.error()), loaded.error().path);
    // Compiling is the validation. A refusal is the answer the caller asked
    // for, not an internal error, so it is reported as a diagnostic rather
    // than as the compiler's opaque message -- but it still exits non-zero,
    // because a validator that always succeeds validates nothing.
    auto compiled = detail::compile_project(loaded.value(), sample_rate);
    if (!compiled)
        return {1, validate_diagnostics_json(compiled.error())};
    return {0, "{\"diagnostics\":[],\"ok\":true}"};
}

OperationResult explain(const ProjectSource& project, std::uint32_t sample_rate) {
    if (sample_rate == 0 || sample_rate > timebase::kMaximumCompiledSampleRate)
        return failure("explain", "sample_rate must be between 1 and 768000", {}, 2);
    auto registry = pulp::timeline::make_builtin_timeline_registry();
    if (!registry)
        return failure("registry", "could not construct the built-in schema registry");
    auto loaded = detail::load_project(project, registry.value());
    if (!loaded)
        return failure("open", persistence_message(loaded.error()), loaded.error().path);
    auto compiled = detail::compile_project(loaded.value(), sample_rate);
    if (!compiled)
        return failure("explain", detail::compile_error_message(compiled.error()));
    auto program = compiled.value()->store.read();
    if (!program)
        return failure("explain", "compiled program was not published");

    // The weakest claim any track is entitled to make, so a caller reading only
    // the top level never over-reads a render as bit-reproducible.
    const auto program_class = pulp::playback::program_reproducibility(*program);
    std::string json =
        "{\"generation\":\"" + std::to_string(program->generation()) +
        "\",\"ok\":true,\"project_id\":\"" + std::to_string(program->project_id().value) +
        "\",\"reproducibility\":\"" +
        std::string(pulp::timeline::reproducibility_class_name(program_class)) +
        "\",\"sequence_id\":\"" + std::to_string(program->sequence_id().value) + "\",\"tracks\":[";
    bool first_track = true;
    for (const auto& track : program->tracks()) {
        if (!first_track)
            json += ",";
        first_track = false;
        json += "{\"audio_regions\":";
        json += std::to_string(track->audio_program() ? track->audio_program()->clips().size() : 0);
        json += ",\"automation\":";
        json += track->automation_program() ? "true" : "false";
        json += ",\"clip_ids\":[";
        bool first_clip = true;
        for (const auto id : track->ordered_clip_ids()) {
            if (!first_clip)
                json += ",";
            first_clip = false;
            json += "\"" + std::to_string(id.value) + "\"";
        }
        json += "],\"note_events\":";
        json += std::to_string(track->arrangement_note_events().size());
        const auto declaration = pulp::playback::track_production_declaration(*track);
        json += ",\"pdc_offset_samples\":null,\"production_mode\":\"";
        json += pulp::timeline::production_mode_name(declaration.mode);
        json += "\",\"reproducibility\":\"";
        json += pulp::timeline::reproducibility_class_name(declaration.reproducibility);
        json += "\",\"track_id\":\"";
        json += std::to_string(track->id().value);
        json += "\"}";
    }
    json += "]}";
    return {0, std::move(json)};
}

OperationResult project_open(std::string_view project) {
    return project_open(ProjectSource::auto_detect(project));
}

OperationResult command_apply(std::string_view project, std::string_view commands,
                              const WriterProfile& profile) {
    return command_apply(ProjectSource::auto_detect(project), commands, profile);
}

OperationResult validate(std::string_view project, std::uint32_t sample_rate) {
    return validate(ProjectSource::auto_detect(project), sample_rate);
}

OperationResult explain(std::string_view project, std::uint32_t sample_rate) {
    return explain(ProjectSource::auto_detect(project), sample_rate);
}

OperationResult render(std::string_view project, const std::filesystem::path& output,
                       std::uint32_t sample_rate, std::uint32_t tail_frames) {
    return render(ProjectSource::auto_detect(project), output, sample_rate, tail_frames);
}

OperationResult schema() {
    auto registry = pulp::timeline::make_builtin_timeline_registry();
    if (!registry)
        return failure("registry", "could not construct the built-in schema registry");
    auto manifest = pulp::timeline::emit_schema_manifest(registry.value());
    if (!manifest)
        return failure("schema", persistence_message(manifest.error()), manifest.error().path);
    return {0, std::move(manifest).value()};
}

} // namespace pulp::tools::timeline
