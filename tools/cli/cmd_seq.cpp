#include "cli_common.hpp"

#include <pulp/runtime/detail/durable_file_replacement.hpp>
#include <pulp/timebase/compiled_tempo_map.hpp>
#include <pulp/timeline/schema_json.hpp>
#include <pulp/timeline/schema_registry.hpp>
#include <pulp/timeline/serialize.hpp>
#include <pulp/tools/timeline/agent.hpp>
#include <pulp/tools/timeline/agent_view_projection.hpp>
#include <pulp/tools/timeline/device_catalog.hpp>
#include <pulp/tools/timeline/writer_profile.hpp>

#include <charconv>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using pulp::tools::timeline::OperationResult;
using pulp::tools::timeline::ProjectSource;

void print_seq_usage() {
    std::cout << "Usage: pulp seq <subcommand> [args]\n\n"
                 "Subcommands:\n"
                 "  schema\n"
                 "  validate <project.json>\n"
                 "  explain <project.json> [--sample-rate <hz>]\n"
                 "  render <project.json> (--out <file.wav> | --stems <new-directory>)\n"
                 "  apply <project.json> <commands.json> [--out <project.json>]\n"
                 "        [--writer-profile <proposal|editor|trusted>]\n"
                 "  capabilities [--writer-profile <proposal|editor|trusted>]\n"
                 "  export <project.json> --format <smf|dawproject> --plan\n"
                 "  export <project.json> --format <smf|dawproject> --out <new-artifact>\n"
                 "         [--accept-loss <concept>]...\n"
                 "  import <input> --format <smf|dawproject> --out <new-directory>\n"
                 "  view outline <project.json>\n"
                 "  view region <project.json> --sequence <id> --start <tick> --end <tick>\n"
                 "       [--limit <n>] [--absolute] [--after <cursor>]\n"
                 "  view diff <project.json> <commands.json>\n"
                 "       [--writer-profile <proposal|editor|trusted>]\n";
}

void print_render_usage(std::string_view command) {
    std::cout
        << "Usage: " << command
        << " <project.json> (--out <file.wav> | --stems <new-directory>)\n"
           "       [--sample-rate <hz>] [--start-tick <tick>] [--end-tick <tick>] [--tail <n>]\n"
           "       --tail (also --tail-frames) renders n extra frames after the region ends so a\n"
           "       ringing delay, reverb, or release is captured instead of cut.\n";
}

int emit(OperationResult result) {
    auto& stream = result ? std::cout : std::cerr;
    stream << result.json << "\n";
    return result.exit_code;
}

enum class ReadTextError { None, OpenFailed, TooLarge, ReadFailed };

struct ReadTextResult {
    std::optional<std::string> text;
    ReadTextError error = ReadTextError::None;
};

ReadTextResult read_text_bounded(const fs::path& path, std::size_t maximum_bytes) {
    std::error_code error;
    const auto file_bytes = fs::file_size(path, error);
    if (error)
        return {{}, ReadTextError::OpenFailed};
    if (file_bytes > maximum_bytes ||
        file_bytes > static_cast<std::uintmax_t>(std::numeric_limits<std::size_t>::max()) ||
        file_bytes > static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max()))
        return {{}, ReadTextError::TooLarge};

    std::ifstream stream(path, std::ios::binary);
    if (!stream)
        return {{}, ReadTextError::OpenFailed};
    std::string text;
    try {
        text.resize(static_cast<std::size_t>(file_bytes));
    } catch (...) {
        return {{}, ReadTextError::ReadFailed};
    }
    if (!text.empty()) {
        stream.read(text.data(), static_cast<std::streamsize>(text.size()));
        if (stream.gcount() != static_cast<std::streamsize>(text.size()))
            return {{}, ReadTextError::ReadFailed};
    }
    char extra = 0;
    if (stream.read(&extra, 1))
        return {{},
                text.size() == maximum_bytes ? ReadTextError::TooLarge : ReadTextError::ReadFailed};
    if (!stream.eof())
        return {{}, ReadTextError::ReadFailed};
    return {std::move(text), ReadTextError::None};
}

enum class AtomicWriteOutcome {
    NotReplaced,
    ReplacedDurably,
    ReplacedButDirectorySyncFailed,
};

AtomicWriteOutcome write_text_atomic(const fs::path& destination, std::string_view text) noexcept {
    auto replacement = pulp::runtime::detail::DurableFileReplacement::create(destination);
    if (!replacement)
        return AtomicWriteOutcome::NotReplaced;
    const auto bytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    if (!replacement->write_all(bytes))
        return AtomicWriteOutcome::NotReplaced;
    switch (replacement->commit()) {
    case pulp::runtime::detail::DurableFileCommitOutcome::NotReplaced:
        return AtomicWriteOutcome::NotReplaced;
    case pulp::runtime::detail::DurableFileCommitOutcome::ReplacedDurably:
        return AtomicWriteOutcome::ReplacedDurably;
    case pulp::runtime::detail::DurableFileCommitOutcome::ReplacedButDirectorySyncFailed:
        return AtomicWriteOutcome::ReplacedButDirectorySyncFailed;
    }
    return AtomicWriteOutcome::NotReplaced;
}

std::optional<std::uint32_t> parse_sample_rate(std::string_view text) {
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value == 0 ||
        value > pulp::timebase::kMaximumCompiledSampleRate)
        return std::nullopt;
    return static_cast<std::uint32_t>(value);
}

/// Parses an unsigned decimal frame count, rejecting trailing characters.
///
/// Zero is a legal tail: it is the length every render produced before the
/// option existed. The upper bound is the width the renderer accepts; whether a
/// given tail actually fits is the render budget's decision, not the parser's.
std::optional<std::uint32_t> parse_tail_frames(std::string_view text) {
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() ||
        value > std::numeric_limits<std::uint32_t>::max())
        return std::nullopt;
    return static_cast<std::uint32_t>(value);
}

/// Parses a signed decimal integer, rejecting trailing characters.
///
/// A tick position is signed because a musical window may legitimately open
/// before the origin.
std::optional<std::int64_t> parse_tick(std::string_view text) {
    std::int64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size())
        return std::nullopt;
    return value;
}

/// Parses an unsigned decimal integer, rejecting trailing characters.
std::optional<std::uint64_t> parse_unsigned(std::string_view text) {
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size())
        return std::nullopt;
    return value;
}

std::optional<std::string> project_member(std::string_view response) {
    auto parsed = pulp::timeline::parse_json(response);
    if (!parsed)
        return std::nullopt;
    const auto* project = parsed.value()->root().find("project");
    if (!project)
        return std::nullopt;
    return std::string(parsed.value()->raw(*project));
}

bool has_package_relative_locator(std::string_view project_json) {
    auto registry = pulp::timeline::make_builtin_timeline_registry();
    if (!registry)
        return true;
    auto project = pulp::timeline::deserialize_project(project_json, registry.value());
    if (!project)
        return true;
    for (const auto& asset : project.value().assets()) {
        for (const auto& locator : asset.locators)
            if (locator.kind == pulp::timeline::AssetLocatorKind::PackageRelative)
                return true;
        for (const auto& representation : asset.representations)
            for (const auto& locator : representation.locators)
                if (locator.kind == pulp::timeline::AssetLocatorKind::PackageRelative)
                    return true;
    }
    return false;
}

std::optional<fs::path> normalized_parent(const fs::path& path) {
    std::error_code error;
    auto absolute = fs::absolute(path, error);
    if (error)
        return std::nullopt;
    auto parent = absolute.lexically_normal().parent_path();
    auto canonical = fs::weakly_canonical(parent, error);
    return error ? std::optional<fs::path>{parent} : std::optional<fs::path>{canonical};
}

bool same_parent_directory(const fs::path& left, const fs::path& right) {
    const auto left_parent = normalized_parent(left);
    const auto right_parent = normalized_parent(right);
    if (!left_parent || !right_parent)
        return false;
    std::error_code error;
    const bool equivalent = fs::equivalent(*left_parent, *right_parent, error);
    return error ? *left_parent == *right_parent : equivalent;
}

/// Resolves a `--writer-profile` selection, or reports the unknown name.
///
/// An unrecognized name is a usage error rather than a fallback to a more
/// permissive authority.
std::optional<pulp::tools::timeline::WriterProfile>
seq_writer_profile(std::string_view name) {
    return pulp::tools::timeline::writer_profile_by_name(name);
}

int bad_seq_usage(std::string_view message) {
    std::cerr << "pulp seq: " << message << "\n\n";
    print_seq_usage();
    return 2;
}

int render_command(std::span<const std::string> args, std::string_view command);

} // namespace

int cmd_seq(const std::vector<std::string>& args) {
    if (args.empty() || args[0] == "help" || args[0] == "--help" || args[0] == "-h") {
        print_seq_usage();
        return 0;
    }

    const auto& subcommand = args[0];
    if (subcommand == "render")
        return render_command(std::span(args).subspan(1), "pulp seq render");
    if (subcommand == "schema") {
        if (args.size() != 1)
            return bad_seq_usage("schema accepts no arguments");
        return emit(pulp::tools::timeline::schema());
    }

    if (subcommand == "validate") {
        if (args.size() != 2)
            return bad_seq_usage("validate requires one project path");
        const auto project = pulp::tools::timeline::filesystem_path_from_utf8(args[1]);
        return emit(pulp::tools::timeline::validate(ProjectSource::file(project)));
    }

    if (subcommand == "explain") {
        if (args.size() != 2 && args.size() != 4)
            return bad_seq_usage("explain requires a project path");
        std::uint32_t sample_rate = 48'000;
        if (args.size() == 4) {
            if (args[2] != "--sample-rate")
                return bad_seq_usage("unknown explain option: " + args[2]);
            const auto parsed = parse_sample_rate(args[3]);
            if (!parsed)
                return bad_seq_usage("--sample-rate must be between 1 and 768000");
            sample_rate = *parsed;
        }
        const auto project = pulp::tools::timeline::filesystem_path_from_utf8(args[1]);
        return emit(pulp::tools::timeline::explain(ProjectSource::file(project), sample_rate));
    }

    if (subcommand == "capabilities") {
        if (args.size() != 1 && args.size() != 3)
            return bad_seq_usage("capabilities accepts an optional --writer-profile");
        if (args.size() == 3) {
            if (args[1] != "--writer-profile")
                return bad_seq_usage("unknown capabilities option: " + args[1]);
            const auto profile = seq_writer_profile(args[2]);
            if (!profile)
                return bad_seq_usage(
                    "unknown --writer-profile: " + args[2] + "; expected one of " +
                    std::string(pulp::tools::timeline::selectable_writer_profile_names()));
            std::cout << pulp::tools::timeline::writer_profile_json(*profile) << "\n";
            return 0;
        }
        // The device catalog rides the no-argument capability object rather
        // than a subcommand of its own: what a caller may author is one
        // question, and a client that must ask twice will eventually ask once
        // and author against half an answer.
        std::cout << "{\"profiles\":["
                  << pulp::tools::timeline::writer_profile_json(
                         pulp::tools::timeline::proposal_writer_profile())
                  << ","
                  << pulp::tools::timeline::writer_profile_json(
                         pulp::tools::timeline::editor_writer_profile())
                  << ","
                  << pulp::tools::timeline::writer_profile_json(
                         pulp::tools::timeline::trusted_writer_profile())
                  << "],\"device_catalog\":" << pulp::tools::timeline::device_catalog_json()
                  << "}\n";
        return 0;
    }

    if (subcommand == "apply") {
        if (args.size() < 3)
            return bad_seq_usage("apply requires project and command JSON paths");
        const auto project_path = pulp::tools::timeline::filesystem_path_from_utf8(args[1]);
        const auto command_path = pulp::tools::timeline::filesystem_path_from_utf8(args[2]);
        // The CLI is an operator surface, so its default authority is the
        // quota-bounded editor profile. A caller selects a narrower proposal
        // authority, or the unrestricted trusted one, by name.
        auto profile = pulp::tools::timeline::editor_writer_profile();
        fs::path output;
        std::string output_argument;
        for (std::size_t index = 3; index < args.size(); ++index) {
            if (args[index] != "--out" && args[index] != "--writer-profile")
                return bad_seq_usage("unknown apply option: " + args[index]);
            if (index + 1 >= args.size())
                return bad_seq_usage("apply option requires a value: " + args[index]);
            const auto& value = args[index + 1];
            if (args[index] == "--out") {
                output = pulp::tools::timeline::filesystem_path_from_utf8(value);
                output_argument = value;
            } else if (args[index] == "--writer-profile") {
                const auto selected = seq_writer_profile(value);
                if (!selected)
                    return bad_seq_usage(
                        "unknown --writer-profile: " + value + "; expected one of " +
                        std::string(pulp::tools::timeline::selectable_writer_profile_names()));
                profile = *selected;
            }
            ++index;
        }
        const auto maximum_command_bytes = pulp::timeline::DecodeLimits{}.max_input_bytes;
        const auto commands = read_text_bounded(command_path, maximum_command_bytes);
        if (!commands.text) {
            if (commands.error == ReadTextError::TooLarge) {
                std::cerr << "pulp seq: command file exceeds " << maximum_command_bytes
                          << " bytes: " << args[2] << "\n";
                return 1;
            }
            std::cerr << "pulp seq: could not read command file: " << args[2] << "\n";
            return 1;
        }
        auto result = pulp::tools::timeline::command_apply(ProjectSource::file(project_path),
                                                           *commands.text, profile);
        if (!result || output.empty())
            return emit(std::move(result));
        const auto project = project_member(result.json);
        if (project && has_package_relative_locator(*project) &&
            !same_parent_directory(project_path, output)) {
            std::cerr << "pulp seq: --out cannot move a project with package-relative media; "
                         "write beside the input project\n";
            return 2;
        }
        if (!project) {
            std::cerr << "pulp seq: could not write project: " << output_argument << "\n";
            return 1;
        }
        const auto written = write_text_atomic(output, *project);
        if (written == AtomicWriteOutcome::NotReplaced) {
            std::cerr << "pulp seq: could not write project: " << output_argument << "\n";
            return 1;
        }
        if (written == AtomicWriteOutcome::ReplacedButDirectorySyncFailed) {
            std::cerr << "pulp seq: project was replaced at " << output_argument
                      << ", but its parent directory could not be synchronized; durability is "
                         "uncertain\n";
            return 1;
        }
        return emit(std::move(result));
    }

    if (subcommand == "export" || subcommand == "import") {
        if (args.size() < 2)
            return bad_seq_usage(subcommand + " requires an input path");
        std::optional<fs::path> output;
        std::string format;
        std::vector<std::string> accepted_losses;
        bool plan_only = false;
        for (std::size_t index = 2; index < args.size(); ++index) {
            if (args[index] == "--out") {
                if (++index == args.size())
                    return bad_seq_usage("--out requires a new directory path");
                output = pulp::tools::timeline::filesystem_path_from_utf8(args[index]);
            } else if (args[index] == "--format") {
                if (++index == args.size())
                    return bad_seq_usage("--format requires smf or dawproject");
                format = args[index];
            } else if (args[index] == "--accept-loss" && subcommand == "export") {
                if (++index == args.size())
                    return bad_seq_usage("--accept-loss requires one concept id");
                accepted_losses.push_back(args[index]);
            } else if (args[index] == "--plan" && subcommand == "export") {
                plan_only = true;
            } else {
                return bad_seq_usage("unknown " + subcommand + " option: " + args[index]);
            }
        }
        if (format.empty())
            return bad_seq_usage(subcommand + " requires --format");
        const auto input = pulp::tools::timeline::filesystem_path_from_utf8(args[1]);
        if (subcommand == "export") {
            if (plan_only) {
                if (output.has_value())
                    return bad_seq_usage("export --plan does not accept --out");
                if (!accepted_losses.empty())
                    return bad_seq_usage("export --plan does not accept --accept-loss");
                return emit(pulp::tools::timeline::plan_export_project(ProjectSource::file(input),
                                                                       format));
            }
            if (!output.has_value())
                return bad_seq_usage("export requires --out unless --plan is used");
            if (output->empty())
                return bad_seq_usage("export --out requires a non-empty new directory path");
            return emit(pulp::tools::timeline::export_project(ProjectSource::file(input), format,
                                                               *output, accepted_losses));
        }
        if (!output.has_value())
            return bad_seq_usage("import requires --out");
        if (output->empty())
            return bad_seq_usage("import --out requires a non-empty new directory path");
        return emit(pulp::tools::timeline::import_project(input, format, *output));
    }

    if (subcommand == "view") {
        if (args.size() < 3)
            return bad_seq_usage("view requires a verb and a project path");
        const auto& verb = args[1];
        const auto project_path = pulp::tools::timeline::filesystem_path_from_utf8(args[2]);

        if (verb == "outline") {
            if (args.size() != 3)
                return bad_seq_usage("view outline accepts only a project path");
            return emit(pulp::tools::timeline::view_outline(ProjectSource::file(project_path)));
        }

        if (verb == "region") {
            pulp::tools::timeline::RegionViewOptions options;
            bool saw_start = false;
            bool saw_end = false;
            for (std::size_t index = 3; index < args.size(); ++index) {
                const auto& option = args[index];
                if (option == "--absolute") {
                    options.absolute = true;
                    continue;
                }
                if (option != "--sequence" && option != "--start" && option != "--end" &&
                    option != "--limit" && option != "--after")
                    return bad_seq_usage("unknown view region option: " + option);
                if (++index == args.size())
                    return bad_seq_usage("view region option requires a value: " + option);
                const auto& value = args[index];
                if (option == "--after") {
                    options.after = value;
                    continue;
                }
                if (option == "--sequence") {
                    const auto parsed = parse_unsigned(value);
                    if (!parsed || *parsed == 0)
                        return bad_seq_usage("--sequence must name a sequence");
                    options.sequence_id = *parsed;
                } else if (option == "--limit") {
                    const auto parsed = parse_unsigned(value);
                    if (!parsed || *parsed == 0)
                        return bad_seq_usage("--limit must be at least 1");
                    options.limit = static_cast<std::size_t>(*parsed);
                } else {
                    const auto parsed = parse_tick(value);
                    if (!parsed)
                        return bad_seq_usage(option + " must be a whole number of ticks");
                    if (option == "--start") {
                        options.start = *parsed;
                        saw_start = true;
                    } else {
                        options.end = *parsed;
                        saw_end = true;
                    }
                }
            }
            if (options.sequence_id == 0)
                return bad_seq_usage("view region requires --sequence");
            if (!saw_start || !saw_end)
                return bad_seq_usage("view region requires --start and --end");
            return emit(
                pulp::tools::timeline::view_region(ProjectSource::file(project_path), options));
        }

        if (verb == "diff") {
            if (args.size() < 4)
                return bad_seq_usage("view diff requires project and command JSON paths");
            const auto command_path = pulp::tools::timeline::filesystem_path_from_utf8(args[3]);
            // A diff is produced by applying the commands to an in-memory copy,
            // so it carries the same authority selection `apply` does.
            auto profile = pulp::tools::timeline::editor_writer_profile();
            for (std::size_t index = 4; index < args.size(); ++index) {
                if (args[index] != "--writer-profile")
                    return bad_seq_usage("unknown view diff option: " + args[index]);
                if (++index == args.size())
                    return bad_seq_usage("--writer-profile requires a value");
                const auto selected = seq_writer_profile(args[index]);
                if (!selected)
                    return bad_seq_usage(
                        "unknown --writer-profile: " + args[index] + "; expected one of " +
                        std::string(pulp::tools::timeline::selectable_writer_profile_names()));
                profile = *selected;
            }
            const auto maximum_command_bytes = pulp::timeline::DecodeLimits{}.max_input_bytes;
            const auto commands = read_text_bounded(command_path, maximum_command_bytes);
            if (!commands.text) {
                if (commands.error == ReadTextError::TooLarge) {
                    std::cerr << "pulp seq: command file exceeds " << maximum_command_bytes
                              << " bytes: " << args[3] << "\n";
                    return 1;
                }
                std::cerr << "pulp seq: could not read command file: " << args[3] << "\n";
                return 1;
            }
            return emit(pulp::tools::timeline::view_diff(ProjectSource::file(project_path),
                                                         *commands.text, profile));
        }

        return bad_seq_usage("unknown view verb: " + verb);
    }

    return bad_seq_usage("unknown subcommand: " + subcommand);
}

namespace {

int render_command(std::span<const std::string> args, std::string_view command) {
    if (args.empty() || args[0] == "help" || args[0] == "--help" || args[0] == "-h") {
        print_render_usage(command);
        return 0;
    }

    fs::path project;
    fs::path output;
    pulp::tools::timeline::BounceOptions options;
    for (std::size_t index = 0; index < args.size(); ++index) {
        const auto& option = args[index];
        if (option == "--out" || option == "--stems") {
            if (!output.empty()) {
                std::cerr << command << ": specify exactly one of --out or --stems\n";
                return 2;
            }
            if (++index == args.size() || args[index].empty() || args[index].starts_with("--")) {
                std::cerr << command << ": " << option << " requires a path\n";
                return 2;
            }
            output = pulp::tools::timeline::filesystem_path_from_utf8(args[index]);
            options.stems = option == "--stems";
        } else if (args[index] == "--sample-rate") {
            if (++index == args.size()) {
                std::cerr << command << ": --sample-rate requires a value\n";
                return 2;
            }
            const auto parsed = parse_sample_rate(args[index]);
            if (!parsed) {
                std::cerr << command << ": --sample-rate must be between 1 and 768000\n";
                return 2;
            }
            options.sample_rate = *parsed;
        } else if (option == "--start-tick" || option == "--end-tick") {
            const auto parsed = ++index < args.size() ? parse_tick(args[index]) : std::nullopt;
            if (!parsed || *parsed < 0) {
                std::cerr << command << ": " << option << " requires a non-negative integer tick\n";
                return 2;
            }
            if (option == "--start-tick")
                options.start_tick = *parsed;
            else
                options.end_tick = *parsed;
        } else if (option == "--tail" || option == "--tail-frames") {
            if (++index == args.size()) {
                std::cerr << command << ": " << option << " requires a value\n";
                return 2;
            }
            const auto parsed = parse_tail_frames(args[index]);
            if (!parsed) {
                std::cerr << command << ": " << option << " must be between 0 and 4294967295\n";
                return 2;
            }
            options.tail_frames = *parsed;
        } else if (args[index].starts_with("-")) {
            std::cerr << command << ": unknown option: " << args[index] << "\n";
            return 2;
        } else if (project.empty()) {
            project = pulp::tools::timeline::filesystem_path_from_utf8(args[index]);
        } else {
            std::cerr << command << ": unexpected argument: " << args[index] << "\n";
            return 2;
        }
    }
    if (project.empty() || output.empty()) {
        print_render_usage(command);
        return 2;
    }
    if (options.end_tick && *options.end_tick <= options.start_tick) {
        std::cerr << command << ": --end-tick must be greater than --start-tick\n";
        return 2;
    }
    return emit(pulp::tools::timeline::render(ProjectSource::file(project), output, options));
}

} // namespace

int cmd_render(const std::vector<std::string>& args) {
    return render_command(args, "pulp render");
}
