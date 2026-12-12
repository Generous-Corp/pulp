#include <pulp/timeline/serialize.hpp>

#include "asset_schema_policy.hpp"
#include "clip_schema_policy.hpp"
#include "bounded_increment.hpp"
#include "json_span_reader.hpp"
#include "project_schema_policy.hpp"
#include "schema_json_validation.hpp"
#include "sequence_schema_policy.hpp"
#include "serialize_internal.hpp"
#include "track_schema_policy.hpp"
#include "track_mixer_fields.hpp"

#include <algorithm>
#include <array>
#include <limits>

namespace pulp::timeline {
namespace {

template <typename T>
runtime::Result<T, PersistenceError> fail(PersistenceErrorCode code, std::size_t offset = 0,
                                          std::uint64_t actual = 0, std::uint64_t limit = 0,
                                          std::string path = {}) {
    return runtime::Result<T, PersistenceError>(
        runtime::Err(PersistenceError{code, offset, actual, limit, std::move(path), std::nullopt}));
}

class StructuralScanner {
  public:
    StructuralScanner(std::string_view source, const DecodeLimits& limits,
                      const SchemaRegistry* registry = nullptr)
        : source_(source), limits_(limits), registry_(registry), reader_(source, limits) {}

    runtime::Result<StructuralPreflightSuccess, PersistenceError> run() {
        if (!scan())
            return failed();
        return runtime::Result<StructuralPreflightSuccess, PersistenceError>(
            runtime::Ok(StructuralPreflightSuccess{}));
    }

    runtime::Result<ProjectSnapshotSummary, PersistenceError> peek() {
        if (!scan())
            return runtime::Result<ProjectSnapshotSummary, PersistenceError>(runtime::Err(error_));
        return runtime::Result<ProjectSnapshotSummary, PersistenceError>(
            runtime::Ok(std::move(summary_)));
    }

  private:
    bool scan() {
        std::size_t position = 0;
        Span root;
        if (!skip_value(position, 0, root))
            return refine_json_error();
        skip_space(position);
        if (position != source_.size()) {
            set_error(PersistenceErrorCode::InvalidJson, position);
            return refine_json_error();
        }
        if (!walk_project(root))
            return false;
        if (registry_)
            if (const auto error = detail::validate_json_syntax_and_limits(source_, limits_)) {
                error_ = *error;
                has_error_ = true;
                return false;
            }
        return true;
    }

    bool refine_json_error() {
        if (registry_ && error_.code == PersistenceErrorCode::InvalidJson)
            if (const auto error = detail::validate_json_syntax_and_limits(source_, limits_))
                error_ = *error;
        return false;
    }

    using Span = detail::JsonSpan;

    struct EnvelopeView {
        std::string type;
        std::uint32_t version = 0;
        Span data{};
        bool valid_shape = false;
    };

    std::string_view source_;
    const DecodeLimits& limits_;
    const SchemaRegistry* registry_;
    detail::JsonSpanReader reader_;
    PersistenceError error_;
    bool has_error_ = false;
    ProjectSnapshotCounts counts_;
    std::size_t audio_loop_points_ = 0;
    std::size_t audio_loop_tags_ = 0;
    std::size_t locators_ = 0;
    std::size_t representations_ = 0;
    ProjectSnapshotSummary summary_;

    runtime::Result<StructuralPreflightSuccess, PersistenceError> failed() const {
        return runtime::Result<StructuralPreflightSuccess, PersistenceError>(runtime::Err(error_));
    }

    void set_error(PersistenceErrorCode code, std::size_t offset, std::uint64_t actual = 0,
                   std::uint64_t limit = 0, std::string path = {}) {
        if (has_error_)
            return;
        has_error_ = true;
        error_ = PersistenceError{code, offset, actual, limit, std::move(path)};
    }

    bool adopt_reader_error() {
        if (reader_.has_error()) {
            const auto& error = reader_.error();
            set_error(error.code, error.byte_offset, error.actual, error.limit, error.path);
        }
        return false;
    }

    void skip_space(std::size_t& position) const noexcept {
        reader_.skip_space(position);
    }
    bool scan_string(std::size_t& position, std::string* captured = nullptr,
                     std::size_t capture_limit = 128) {
        return reader_.scan_string(position, captured, capture_limit) || adopt_reader_error();
    }
    bool skip_value(std::size_t& position, std::size_t depth, Span& span) {
        return reader_.skip_value(position, depth, span) || adopt_reader_error();
    }
    bool member(Span object, std::string_view wanted, Span& result, bool& found) {
        return reader_.member(object, wanted, result, found) || adopt_reader_error();
    }
    bool members(Span object, std::span<detail::JsonSpanMember> wanted,
                 std::size_t* member_count = nullptr) {
        return reader_.members(object, wanted, member_count) || adopt_reader_error();
    }
    bool string_value(Span span, std::string& value) {
        return reader_.string_value(span, value) || adopt_reader_error();
    }
    bool u32_value(Span span, std::uint32_t& value) const noexcept {
        return reader_.u32_value(span, value);
    }

    bool envelope(Span value, std::string& type, std::uint32_t& version, Span& data,
                  bool& valid_shape) {
        std::array requested{
            detail::JsonSpanMember{"data"},
            detail::JsonSpanMember{"type_name"},
            detail::JsonSpanMember{"version"},
        };
        std::size_t member_count = 0;
        if (!members(value, requested, &member_count))
            return false;
        valid_shape = false;
        if (!requested[1].found)
            return true;
        if (!string_value(requested[1].span, type))
            return false;
        if (!requested[2].found || !requested[0].found)
            return true;
        data = requested[0].span;
        valid_shape = member_count == requested.size() && u32_value(requested[2].span, version) &&
                      data.begin < data.end && source_[data.begin] == '{';
        return true;
    }

    bool require_structural_shape(bool valid_shape, std::uint32_t version, const std::string& path,
                                  std::size_t offset, std::uint32_t minimum_version = 1,
                                  std::uint32_t maximum_version = 1) {
        if (!valid_shape) {
            set_error(PersistenceErrorCode::InvalidSchema, offset, 0, 0, path);
            return false;
        }
        if (version >= minimum_version && version <= maximum_version)
            return true;
        set_error(PersistenceErrorCode::UnsupportedSchemaVersion, offset, version, maximum_version,
                  path);
        return false;
    }

    bool structural_envelope(Span value, std::string_view expected_type, const std::string& path,
                             EnvelopeView& result, std::uint32_t minimum_version = 1,
                             std::uint32_t maximum_version = 1) {
        if (!envelope(value, result.type, result.version, result.data, result.valid_shape))
            return false;
        if (result.type != expected_type) {
            set_error(PersistenceErrorCode::InvalidSchema, value.begin, 0, 0, path);
            return false;
        }
        return require_structural_shape(result.valid_shape, result.version, path, value.begin,
                                        minimum_version, maximum_version);
    }

    enum ValueShape : std::uint8_t {
        StringShape = 1 << 0,
        ObjectShape = 1 << 1,
        ArrayShape = 1 << 2,
        NullShape = 1 << 3,
        NumberShape = 1 << 4,
        BooleanShape = 1 << 5,
    };

    bool has_shape(Span value, std::uint8_t allowed) const noexcept {
        if (value.begin >= value.end)
            return false;
        const auto first = source_[value.begin];
        const auto shape = first == '"'                                     ? StringShape
                           : first == '{'                                   ? ObjectShape
                           : first == '['                                   ? ArrayShape
                           : first == 'n'                                   ? NullShape
                           : first == 't' || first == 'f'                   ? BooleanShape
                           : first == '-' || (first >= '0' && first <= '9') ? NumberShape
                                                                            : 0;
        return (allowed & shape) != 0;
    }

    bool require_member(Span object, std::string_view name, std::uint8_t allowed,
                        const std::string& path,
                        PersistenceErrorCode missing_code = PersistenceErrorCode::InvalidSchema) {
        Span value;
        bool found = false;
        if (!member(object, name, value, found))
            return false;
        if (found && has_shape(value, allowed))
            return true;
        set_error(found ? PersistenceErrorCode::InvalidSchema : missing_code,
                  found ? value.begin : object.begin, 0, 0, path + "/" + std::string(name));
        return false;
    }

    // Rejects a payload that carries a member its declared version predates.
    bool forbid_members(Span object, std::initializer_list<std::string_view> names,
                        const std::string& path) {
        for (const auto name : names) {
            Span value;
            bool found = false;
            if (!member(object, name, value, found))
                return false;
            if (found) {
                set_error(PersistenceErrorCode::InvalidSchema, value.begin, 0, 0,
                          path + "/" + std::string(name));
                return false;
            }
        }
        return true;
    }

    bool require_shape(const detail::JsonSpanMember& member, std::uint8_t allowed,
                       std::size_t object_offset, const std::string& path,
                       PersistenceErrorCode missing_code = PersistenceErrorCode::InvalidSchema) {
        if (member.found && has_shape(member.span, allowed))
            return true;
        set_error(member.found ? PersistenceErrorCode::InvalidSchema : missing_code,
                  member.found ? member.span.begin : object_offset, 0, 0,
                  path + "/" + std::string(member.name));
        return false;
    }

    template <typename ElementFn>
    bool governed_array(Span array, std::size_t& count, std::size_t maximum,
                        const std::string& path, ElementFn&& visit) {
        std::size_t position = array.begin;
        skip_space(position);
        if (position >= array.end || source_[position++] != '[') {
            set_error(PersistenceErrorCode::InvalidSchema, array.begin, 0, 0, path);
            return false;
        }
        skip_space(position);
        if (position < array.end && source_[position] == ']')
            return true;
        std::size_t index = 0;
        for (;;) {
            skip_space(position);
            const auto increment = detail::bounded_increment(count, maximum);
            if (!increment) {
                set_error(PersistenceErrorCode::LimitExceeded, position, increment.actual, maximum,
                          path);
                return false;
            }
            Span element;
            if (!skip_value(position, 1, element) || !visit(element, index))
                return false;
            ++index;
            skip_space(position);
            if (position < array.end && source_[position] == ']')
                return true;
            if (position >= array.end || source_[position++] != ',') {
                set_error(PersistenceErrorCode::InvalidJson, position);
                return false;
            }
        }
    }

    bool walk_project(Span value) {
        std::string type;
        std::uint32_t version = 0;
        Span data;
        bool valid_shape = false;
        if (!envelope(value, type, version, data, valid_shape))
            return false;
        if (type != detail::project_schema_policy.type_name) {
            set_error(PersistenceErrorCode::InvalidSchema, value.begin);
            return false;
        }
        if (!require_structural_shape(valid_shape, version, "", value.begin,
                                      detail::project_schema_policy.oldest_readable_version,
                                      detail::project_schema_policy.current_version))
            return false;
        std::array requested{
            detail::JsonSpanMember{"assets"},
            detail::JsonSpanMember{"id"},
            detail::JsonSpanMember{"name"},
            detail::JsonSpanMember{"next_item_id"},
            detail::JsonSpanMember{"root_sequence_id"},
            detail::JsonSpanMember{"sequences"},
            detail::JsonSpanMember{"session_start"},
            detail::JsonSpanMember{"tuning"},
        };
        if (!members(data, requested))
            return false;
        const auto assets = requested[0].span;
        const auto id = requested[1].span;
        const auto name = requested[2].span;
        const auto next = requested[3].span;
        const auto root = requested[4].span;
        const auto sequences = requested[5].span;
        const auto has_assets = requested[0].found;
        const auto has_id = requested[1].found;
        const auto has_name = requested[2].found;
        const auto has_next = requested[3].found;
        const auto has_root = requested[4].found;
        const auto has_sequences = requested[5].found;
        if (!has_id || !has_name || !has_next || !has_root || !has_shape(id, StringShape) ||
            !has_shape(name, StringShape) || !has_shape(next, StringShape) ||
            !has_shape(root, StringShape)) {
            set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0, "/data");
            return false;
        }
        if (!has_assets || !has_sequences) {
            set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0, "/data");
            return false;
        }
        // The session origin is optional, but a payload older than its
        // introducing version may not carry it at all.
        if (requested[6].found &&
            (!detail::project_schema_policy.supports_session_start(version) ||
             !has_shape(requested[6].span, ObjectShape) ||
             !require_member(requested[6].span, "sample_rate", ObjectShape,
                             "/data/session_start") ||
             !require_member(requested[6].span, "start", StringShape, "/data/session_start"))) {
            if (!has_error_)
                set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0,
                          "/data/session_start");
            return false;
        }
        // The tuning is optional on the same terms as the session origin above.
        if (requested[7].found) {
            if (!detail::project_schema_policy.supports_tuning(version)) {
                set_error(PersistenceErrorCode::InvalidSchema, requested[7].span.begin, 0, 0,
                          "/data/tuning");
                return false;
            }
            if (!walk_tuning(requested[7].span, "/data/tuning"))
                return false;
        }
        if (has_assets &&
            !governed_array(assets, counts_.assets, limits_.max_assets, "/data/assets",
                            [&](Span element, std::size_t index) {
                                return walk_asset(element, "/data/assets/" + std::to_string(index));
                            }))
            return false;
        if (has_sequences &&
            !governed_array(sequences, counts_.sequences, limits_.max_sequences, "/data/sequences",
                            [&](Span element, std::size_t index) {
                                return walk_sequence(element,
                                                     "/data/sequences/" + std::to_string(index));
                            }))
            return false;
        if (!registry_)
            return true;

        std::uint64_t decoded_id = 0;
        std::uint64_t decoded_next = 0;
        std::uint64_t decoded_root = 0;
        std::string decoded_name;
        if (!reader_.canonical_u64(id, decoded_id, "/data/id") ||
            !reader_.decoded_string(name, decoded_name, "/data/name") ||
            !reader_.canonical_u64(next, decoded_next, "/data/next_item_id") ||
            !reader_.canonical_u64(root, decoded_root, "/data/root_sequence_id")) {
            adopt_reader_error();
            return false;
        }
        summary_.schema_version = version;
        summary_.project_id = ItemId{decoded_id};
        summary_.name = std::move(decoded_name);
        summary_.next_item_id = decoded_next;
        summary_.root_sequence_id = ItemId{decoded_root};
        summary_.counts = counts_;
        return true;
    }

    bool walk_asset(Span value, const std::string& path) {
        std::string type;
        std::uint32_t version = 0;
        Span data;
        bool valid_shape = false;
        if (!envelope(value, type, version, data, valid_shape))
            return false;
        if (type != "pulp.timeline.asset") {
            set_error(PersistenceErrorCode::InvalidSchema, value.begin, 0, 0, path);
            return false;
        }
        if (!require_structural_shape(valid_shape, version, path, value.begin,
                                      detail::asset_schema_policy.oldest_readable_version,
                                      detail::asset_schema_policy.current_version))
            return false;
        const auto data_path = path + "/data";
        if (!require_member(data, "content_hash", StringShape, data_path) ||
            !require_member(data, "frame_count", StringShape, data_path) ||
            !require_member(data, "id", StringShape, data_path) ||
            !require_member(data, "name", StringShape, data_path) ||
            !require_member(data, "sample_rate", ObjectShape, data_path) ||
            !require_member(data, "storage_policy", StringShape, data_path))
            return false;
        Span locators;
        Span representations;
        bool has_locators = false;
        bool has_representations = false;
        if (!member(data, "locators", locators, has_locators) ||
            !member(data, "representations", representations, has_representations))
            return false;
        if (!has_locators || !has_representations) {
            set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0, path + "/data");
            return false;
        }
        if (has_locators &&
            !governed_array(locators, locators_, limits_.max_locators, path + "/data/locators",
                            [](Span, std::size_t) { return true; }))
            return false;
        if (has_representations &&
            !governed_array(representations, representations_, limits_.max_representations,
                            path + "/data/representations", [&](Span element, std::size_t index) {
                                return walk_representation(element, path +
                                                                        "/data/representations/" +
                                                                        std::to_string(index));
                            }))
            return false;
        Span loop_info;
        bool has_loop_info = false;
        if (!member(data, "loop_info", loop_info, has_loop_info))
            return false;
        if (!has_loop_info)
            return true;
        if (!detail::asset_schema_policy.supports_loop_info(version) ||
            !has_shape(loop_info, ObjectShape)) {
            set_error(PersistenceErrorCode::InvalidSchema, loop_info.begin, 0, 0,
                      data_path + "/loop_info");
            return false;
        }
        Span points;
        Span tags;
        bool has_points = false;
        bool has_tags = false;
        if (!member(loop_info, "points", points, has_points) ||
            !member(loop_info, "tags", tags, has_tags))
            return false;
        if (!has_points || !has_tags) {
            set_error(PersistenceErrorCode::InvalidSchema, loop_info.begin, 0, 0,
                      data_path + "/loop_info");
            return false;
        }
        if (!governed_array(points, audio_loop_points_, limits_.max_audio_loop_points,
                            data_path + "/loop_info/points",
                            [](Span, std::size_t) { return true; }))
            return false;
        return governed_array(tags, audio_loop_tags_, limits_.max_audio_loop_tags,
                              data_path + "/loop_info/tags",
                              [](Span tag, std::size_t) { return tag.begin < tag.end; });
    }

    bool walk_representation(Span value, const std::string& path) {
        EnvelopeView representation;
        if (!structural_envelope(value, "pulp.timeline.asset_representation", path, representation))
            return false;
        const auto data = representation.data;
        const auto data_path = path + "/data";
        if (!require_member(data, "content_hash", StringShape, data_path) ||
            !require_member(data, "role", StringShape, data_path) ||
            !require_member(data, "storage_policy", StringShape, data_path))
            return false;
        Span locators;
        bool found = false;
        if (!member(data, "locators", locators, found))
            return false;
        if (!found) {
            set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0,
                      path + "/data/locators");
            return false;
        }
        return governed_array(locators, locators_, limits_.max_locators, path + "/data/locators",
                              [](Span, std::size_t) { return true; });
    }

    bool walk_sequence(Span value, const std::string& path) {
        std::string type;
        std::uint32_t version = 0;
        Span data;
        bool valid_shape = false;
        if (!envelope(value, type, version, data, valid_shape))
            return false;
        if (type != detail::sequence_schema_policy.type_name) {
            set_error(PersistenceErrorCode::InvalidSchema, value.begin, 0, 0, path);
            return false;
        }
        if (!require_structural_shape(valid_shape, version, path, value.begin,
                                      detail::sequence_schema_policy.oldest_readable_version,
                                      detail::sequence_schema_policy.current_version))
            return false;
        const auto data_path = path + "/data";
        std::array requested{
            detail::JsonSpanMember{"absolute_duration"},
            detail::JsonSpanMember{"chord_scale_lane"},
            detail::JsonSpanMember{"dynamics_lane"},
            detail::JsonSpanMember{"groove"},
            detail::JsonSpanMember{"id"},
            detail::JsonSpanMember{"markers"},
            detail::JsonSpanMember{"musical_duration"},
            detail::JsonSpanMember{"name"},
            detail::JsonSpanMember{"regions"},
            detail::JsonSpanMember{"scenes"},
            detail::JsonSpanMember{"track_order"},
            detail::JsonSpanMember{"tracks"},
        };
        // These indices are positional into `requested`, which is in canonical
        // alphabetical order. Inserting a member re-numbers every one after it,
        // and doing so wrongly still compiles and silently reads the neighbour.
        if (!members(data, requested))
            return false;
        if (!require_shape(requested[0], ObjectShape | NullShape, data.begin, data_path) ||
            !require_shape(requested[4], StringShape, data.begin, data_path) ||
            !require_shape(requested[6], StringShape | NullShape, data.begin, data_path) ||
            !require_shape(requested[7], StringShape, data.begin, data_path))
            return false;
        // Markers and regions arrive together at v2: a payload that declares one
        // without the other, or carries either at v1, is rejected rather than
        // silently half-decoded.
        const auto requires_annotations =
            detail::sequence_schema_policy.requires_annotations(version);
        const auto markers = requested[5].span;
        const auto regions = requested[8].span;
        if (requires_annotations != requested[5].found ||
            (requested[5].found && !has_shape(markers, ArrayShape))) {
            set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0,
                      data_path + "/markers");
            return false;
        }
        if (requires_annotations != requested[8].found ||
            (requested[8].found && !has_shape(regions, ArrayShape))) {
            set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0,
                      data_path + "/regions");
            return false;
        }
        // The chord/scale lane arrives at v3, one version after the annotations,
        // so it is gated on its own predicate rather than on requires_annotations.
        const auto requires_chord_scale_lane =
            detail::sequence_schema_policy.requires_chord_scale_lane(version);
        const auto chord_scale_lane = requested[1].span;
        if (requires_chord_scale_lane != requested[1].found ||
            (requested[1].found && !has_shape(chord_scale_lane, ArrayShape))) {
            set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0,
                      data_path + "/chord_scale_lane");
            return false;
        }
        // The dynamics lane arrives at v8, so a version below that must not
        // carry it and a version at or above it must.
        const auto requires_dynamics_lane =
            detail::sequence_schema_policy.requires_dynamics_lane(version);
        const auto dynamics_lane = requested[2].span;
        if (requires_dynamics_lane != requested[2].found ||
            (requested[2].found && !has_shape(dynamics_lane, ArrayShape))) {
            set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0,
                      data_path + "/dynamics_lane");
            return false;
        }
        // The groove arrives at v4, one version after the chord lane, so it is
        // gated on its own predicate too.
        const auto requires_groove = detail::sequence_schema_policy.requires_groove(version);
        const auto groove = requested[3].span;
        if (requires_groove != requested[3].found ||
            (requested[3].found && !has_shape(groove, ObjectShape))) {
            set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0, data_path + "/groove");
            return false;
        }
        if (requested[3].found && !walk_groove(groove, data_path + "/groove"))
            return false;
        const auto requires_scenes = detail::sequence_schema_policy.requires_scenes(version);
        if (requires_scenes != requested[9].found ||
            (requested[9].found && !has_shape(requested[9].span, ArrayShape))) {
            set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0, data_path + "/scenes");
            return false;
        }
        const auto requires_section_role =
            detail::sequence_schema_policy.requires_section_role(version);
        const auto requires_chord_detail =
            detail::sequence_schema_policy.requires_chord_detail(version);
        const auto requires_track_order =
            detail::sequence_schema_policy.requires_track_order(version);
        if (requires_track_order != requested[10].found ||
            (requested[10].found && !has_shape(requested[10].span, ArrayShape))) {
            set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0,
                      data_path + "/track_order");
            return false;
        }
        if (!requested[11].found) {
            set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0, path + "/data/tracks");
            return false;
        }
        if (requested[5].found &&
            !governed_array(markers, counts_.markers, limits_.max_markers, data_path + "/markers",
                            [&](Span element, std::size_t index) {
                                return walk_annotation(element, "pulp.timeline.marker", false,
                                                       false,
                                                       data_path + "/markers/" +
                                                           std::to_string(index));
                            }))
            return false;
        if (requested[8].found &&
            !governed_array(regions, counts_.regions, limits_.max_regions, data_path + "/regions",
                            [&](Span element, std::size_t index) {
                                return walk_annotation(element, "pulp.timeline.region", true,
                                                       requires_section_role,
                                                       data_path + "/regions/" +
                                                           std::to_string(index));
                            }))
            return false;
        if (requested[1].found &&
            !governed_array(
                chord_scale_lane, counts_.chord_scale_events, limits_.max_chord_scale_events,
                data_path + "/chord_scale_lane", [&](Span event, std::size_t index) {
                    const auto event_path =
                        data_path + "/chord_scale_lane/" + std::to_string(index);
                    if (!require_member(event, "chord_quality", StringShape, event_path) ||
                        !require_member(event, "chord_root", NumberShape, event_path) ||
                        !require_member(event, "position", StringShape, event_path) ||
                        !require_member(event, "scale_mode", StringShape, event_path) ||
                        !require_member(event, "scale_root", NumberShape, event_path))
                        return false;
                    if (requires_chord_detail)
                        return require_member(event, "chord_bass", NumberShape | NullShape,
                                              event_path) &&
                               require_member(event, "chord_extensions", NumberShape,
                                              event_path) &&
                               require_member(event, "voicing", StringShape | NullShape,
                                              event_path);
                    // An older version carrying the detail is a contradiction,
                    // not a document to read the detail out of.
                    return forbid_members(event, {"chord_bass", "chord_extensions", "voicing"},
                                          event_path);
                }))
            return false;
        if (requested[2].found &&
            !governed_array(
                dynamics_lane, counts_.dynamics_events, limits_.max_dynamics_events,
                data_path + "/dynamics_lane", [&](Span event, std::size_t index) {
                    const auto event_path = data_path + "/dynamics_lane/" + std::to_string(index);
                    return require_member(event, "intensity_bits", StringShape, event_path) &&
                           require_member(event, "interpolation", StringShape, event_path) &&
                           require_member(event, "position", StringShape, event_path);
                }))
            return false;
        if (requested[9].found &&
            !governed_array(requested[9].span, counts_.scenes, limits_.max_scenes,
                            data_path + "/scenes", [&](Span scene, std::size_t index) {
                                return walk_scene(scene,
                                                  data_path + "/scenes/" + std::to_string(index));
                            }))
            return false;
        // The order names existing tracks, so it can never legitimately hold more
        // entries than a sequence may hold tracks. The count is local rather than
        // shared with counts_.tracks: charging both arrays to one quota would
        // halve how many tracks a document may actually carry.
        std::size_t order_entries = 0;
        if (requested[10].found &&
            !governed_array(requested[10].span, order_entries, limits_.max_tracks,
                            data_path + "/track_order", [&](Span entry, std::size_t index) {
                                if (has_shape(entry, StringShape))
                                    return true;
                                set_error(PersistenceErrorCode::InvalidSchema, entry.begin, 0, 0,
                                          data_path + "/track_order/" + std::to_string(index));
                                return false;
                            }))
            return false;
        const auto tracks = requested[11].span;
        return governed_array(tracks, counts_.tracks, limits_.max_tracks, path + "/data/tracks",
                              [&](Span element, std::size_t index) {
                                  return walk_track(element,
                                                    path + "/data/tracks/" + std::to_string(index));
                              });
    }

    bool walk_groove(Span value, const std::string& path) {
        return require_member(value, "name", StringShape, path) &&
               require_member(value, "step", StringShape, path) &&
               require_member(value, "swing_denominator", StringShape, path) &&
               require_member(value, "swing_grid", StringShape, path) &&
               require_member(value, "swing_numerator", StringShape, path) &&
               require_member(value, "timing_strength", NumberShape, path) &&
               require_member(value, "velocity_strength", NumberShape, path) &&
               steps_within_quota(value, path);
    }

    bool steps_within_quota(Span groove, const std::string& path) {
        Span steps;
        bool found = false;
        if (!member(groove, "steps", steps, found))
            return false;
        if (!found) {
            set_error(PersistenceErrorCode::InvalidSchema, groove.begin, 0, 0, path + "/steps");
            return false;
        }
        return governed_array(
            steps, counts_.groove_steps, limits_.max_groove_steps, path + "/steps",
            [&](Span step, std::size_t index) {
                const auto step_path = path + "/steps/" + std::to_string(index);
                return require_member(step, "timing_offset", StringShape, step_path) &&
                       require_member(step, "velocity_scale", NumberShape, step_path);
            });
    }

    bool walk_scene(Span value, const std::string& path) {
        EnvelopeView scene;
        if (!structural_envelope(value, "pulp.timeline.scene", path, scene))
            return false;
        const auto data_path = path + "/data";
        if (!require_member(scene.data, "id", StringShape, data_path) ||
            !require_member(scene.data, "name", StringShape, data_path))
            return false;
        Span slots;
        bool found = false;
        if (!member(scene.data, "slots", slots, found))
            return false;
        if (!found || !has_shape(slots, ArrayShape)) {
            set_error(PersistenceErrorCode::InvalidSchema, found ? slots.begin : scene.data.begin,
                      0, 0, data_path + "/slots");
            return false;
        }
        return governed_array(
            slots, counts_.slots, limits_.max_slots, data_path + "/slots",
            [&](Span slot, std::size_t index) {
                const auto slot_path = data_path + "/slots/" + std::to_string(index);
                EnvelopeView slot_view;
                return structural_envelope(slot, "pulp.timeline.slot", slot_path, slot_view) &&
                       require_member(slot_view.data, "clip_id", StringShape,
                                      slot_path + "/data") &&
                       require_member(slot_view.data, "follow", ObjectShape, slot_path + "/data") &&
                       require_member(slot_view.data, "id", StringShape, slot_path + "/data") &&
                       require_member(slot_view.data, "launch_quantize", ObjectShape,
                                      slot_path + "/data");
            });
    }

    // The four members a tuning object always carries. The two payload hashes
    // are written as null when unused rather than omitted, so both are required
    // members whose shape admits null.
    bool walk_tuning(Span value, const std::string& path) {
        if (!has_shape(value, ObjectShape)) {
            set_error(PersistenceErrorCode::InvalidSchema, value.begin, 0, 0, path);
            return false;
        }
        return require_member(value, "keyboard_map_content", StringShape | NullShape, path) &&
               require_member(value, "reference_pitch_millihertz", NumberShape, path) &&
               require_member(value, "scale_content", StringShape | NullShape, path) &&
               require_member(value, "system", StringShape, path);
    }

    // Markers and regions share an envelope shape; a region additionally carries
    // its span length and, from the sequence version that introduced it, a role.
    bool walk_annotation(Span value, std::string_view expected_type, bool has_duration,
                         bool requires_role, const std::string& path) {
        EnvelopeView annotation;
        if (!structural_envelope(value, expected_type, path, annotation))
            return false;
        const auto data_path = path + "/data";
        if (!require_member(annotation.data, "id", StringShape, data_path) ||
            !require_member(annotation.data, "name", StringShape, data_path) ||
            !require_member(annotation.data, "position", StringShape, data_path) ||
            (has_duration && !require_member(annotation.data, "duration", StringShape, data_path)))
            return false;
        Span color;
        bool has_color = false;
        if (!member(annotation.data, "color", color, has_color))
            return false;
        if (has_color && !has_shape(color, NumberShape)) {
            set_error(PersistenceErrorCode::InvalidSchema, color.begin, 0, 0, data_path + "/color");
            return false;
        }
        Span role;
        bool has_role = false;
        if (!member(annotation.data, "role", role, has_role))
            return false;
        if (requires_role != has_role || (has_role && !has_shape(role, StringShape))) {
            set_error(PersistenceErrorCode::InvalidSchema, annotation.data.begin, 0, 0,
                      data_path + "/role");
            return false;
        }
        return true;
    }

    bool walk_track(Span value, const std::string& path) {
        EnvelopeView track;
        if (!structural_envelope(value, detail::track_schema_policy.type_name, path, track,
                                 detail::track_schema_policy.oldest_readable_version,
                                 detail::track_schema_policy.current_version))
            return false;
        const auto version = track.version;
        const auto data = track.data;
        const auto data_path = path + "/data";
        std::array requested{
            detail::JsonSpanMember{"automation_lanes"},
            detail::JsonSpanMember{"clips"},
            detail::JsonSpanMember{"device_chain"},
            detail::JsonSpanMember{"freeze"},
            detail::JsonSpanMember{"id"},
            detail::JsonSpanMember{"mixer"},
            detail::JsonSpanMember{"name"},
            detail::JsonSpanMember{"record_armed"},
            detail::JsonSpanMember{"take_lanes"},
            // Appended rather than inserted alphabetically: the reads below
            // index this array positionally, so a new name in the middle would
            // silently re-point every later one.
            detail::JsonSpanMember{"tuning"},
            detail::JsonSpanMember{"modulators"},
            detail::JsonSpanMember{"macros"},
            detail::JsonSpanMember{"modulation_routes"},
        };
        if (!members(data, requested))
            return false;
        const auto automation = requested[0].span;
        const auto clips = requested[1].span;
        const auto devices = requested[2].span;
        const auto freeze = requested[3].span;
        const auto mixer = requested[5].span;
        const auto record_armed = requested[7].span;
        const auto take_lanes = requested[8].span;
        const auto has_automation = requested[0].found;
        const auto has_clips = requested[1].found;
        const auto has_devices = requested[2].found;
        const auto has_freeze = requested[3].found;
        const auto has_mixer = requested[5].found;
        const auto has_record_armed = requested[7].found;
        const auto has_take_lanes = requested[8].found;
        const auto modulators = requested[10].span;
        const auto macros = requested[11].span;
        const auto routes = requested[12].span;
        const auto has_modulators = requested[10].found;
        const auto has_macros = requested[11].found;
        const auto has_routes = requested[12].found;
        if (!require_shape(requested[4], StringShape, data.begin, data_path) ||
            !require_shape(requested[6], StringShape, data.begin, data_path))
            return false;
        const auto requires_devices = detail::track_schema_policy.requires_device_chain(version);
        const auto requires_automation = detail::track_schema_policy.requires_automation(version);
        const auto requires_takes = detail::track_schema_policy.requires_takes(version);
        const auto supports_freeze = detail::track_schema_policy.supports_freeze(version);
        const auto supports_mixer = detail::track_schema_policy.supports_mixer(version);
        // The tuning is optional at and above its introducing version, and
        // forbidden below it.
        if (requested[9].found) {
            if (!detail::track_schema_policy.supports_tuning(version)) {
                set_error(PersistenceErrorCode::InvalidSchema, requested[9].span.begin, 0, 0,
                          data_path + "/tuning");
                return false;
            }
            if (!walk_tuning(requested[9].span, data_path + "/tuning"))
                return false;
        }
        const auto supports_modulation = detail::track_schema_policy.supports_modulation(version);
        if (!supports_modulation && (has_modulators || has_macros || has_routes)) {
            set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0,
                      data_path + (has_modulators   ? "/modulators"
                                   : has_macros ? "/macros"
                                                : "/modulation_routes"));
            return false;
        }
        if (!has_clips || requires_devices != has_devices ||
            requires_automation != has_automation || requires_takes != has_take_lanes ||
            requires_takes != has_record_armed || (!supports_freeze && has_freeze) ||
            (!supports_mixer && has_mixer) ||
            (has_take_lanes && !has_shape(take_lanes, ArrayShape)) ||
            (has_record_armed && !has_shape(record_armed, BooleanShape))) {
            auto invalid_path = path + "/data/clips";
            if (has_clips) {
                if (!supports_freeze && has_freeze)
                    invalid_path = path + "/data/freeze";
                else if (!supports_mixer && has_mixer)
                    invalid_path = path + "/data/mixer";
                else if (requires_takes != has_record_armed ||
                         (has_record_armed && !has_shape(record_armed, BooleanShape)))
                    invalid_path = path + "/data/record_armed";
                else if (requires_takes != has_take_lanes)
                    invalid_path = path + "/data/take_lanes";
                else if (has_take_lanes && !has_shape(take_lanes, ArrayShape))
                    invalid_path = path + "/data/take_lanes";
                else if (requires_automation != has_automation)
                    invalid_path = path + "/data/automation_lanes";
                else
                    invalid_path = path + "/data/device_chain";
            }
            set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0,
                      std::move(invalid_path));
            return false;
        }
        if (has_freeze &&
            (!require_member(freeze, "asset_id", StringShape, data_path + "/freeze") ||
             !require_member(freeze, "frame_count", StringShape, data_path + "/freeze") ||
             !require_member(freeze, "placement_start", StringShape, data_path + "/freeze") ||
             !require_member(freeze, "render_plan_hash", StringShape, data_path + "/freeze") ||
             !require_member(freeze, "sample_rate", ObjectShape, data_path + "/freeze") ||
             !require_member(freeze, "source_start", StringShape, data_path + "/freeze")))
            return false;
        if (has_mixer) {
            const auto mixer_path = data_path + "/mixer";
            if (!require_member(mixer, "gain_linear_bits", StringShape, mixer_path) ||
                !require_member(mixer, "pan_bits", StringShape, mixer_path))
                return false;
            std::array flags{
                detail::JsonSpanMember{detail::track_mixer_flags[0].first},
                detail::JsonSpanMember{detail::track_mixer_flags[1].first},
                detail::JsonSpanMember{detail::track_mixer_flags[2].first},
                detail::JsonSpanMember{detail::track_mixer_flags[3].first},
            };
            if (!members(mixer, flags))
                return false;
            for (const auto& flag : flags) {
                if (flag.found &&
                    !require_shape(
                        flag,
                        version >= detail::track_schema_policy.mixer_flags_introduced_version
                            ? BooleanShape
                            : 0,
                        mixer.begin, mixer_path))
                    return false;
            }
        }
        if (!governed_array(clips, counts_.clips, limits_.max_clips, path + "/data/clips",
                            [&](Span element, std::size_t index) {
                                return walk_clip(element,
                                                 path + "/data/clips/" + std::to_string(index));
                            }))
            return false;
        if (has_automation &&
            !governed_array(automation, counts_.automation_lanes, limits_.max_automation_lanes,
                            path + "/data/automation_lanes", [&](Span element, std::size_t index) {
                                return walk_automation_lane(element, path +
                                                                         "/data/automation_lanes/" +
                                                                         std::to_string(index));
                            }))
            return false;
        if (has_devices &&
            !governed_array(devices, counts_.device_placements, limits_.max_device_placements,
                            path + "/data/device_chain", [&](Span element, std::size_t index) {
                                return walk_device_placement(element, path + "/data/device_chain/" +
                                                                          std::to_string(index));
                            }))
            return false;
        // Every optional modulation array is charged against its own quota here,
        // so an untrusted document cannot spend unbounded memory on routes the
        // way it cannot on notes or automation points.
        if (has_modulators &&
            !governed_array(modulators, counts_.modulators, limits_.max_modulators,
                            path + "/data/modulators", [&](Span element, std::size_t index) {
                                return walk_modulation_entry(
                                    element, "pulp.timeline.modulator",
                                    path + "/data/modulators/" + std::to_string(index));
                            }))
            return false;
        if (has_macros &&
            !governed_array(macros, counts_.macro_controls, limits_.max_macro_controls,
                            path + "/data/macros", [&](Span element, std::size_t index) {
                                return walk_modulation_entry(
                                    element, "pulp.timeline.macro_control",
                                    path + "/data/macros/" + std::to_string(index));
                            }))
            return false;
        if (has_routes &&
            !governed_array(routes, counts_.modulation_routes, limits_.max_modulation_routes,
                            path + "/data/modulation_routes",
                            [&](Span element, std::size_t index) {
                                return walk_modulation_entry(
                                    element, "pulp.timeline.modulation_route",
                                    path + "/data/modulation_routes/" + std::to_string(index));
                            }))
            return false;
        return !has_take_lanes ||
               governed_array(take_lanes, counts_.take_lanes, limits_.max_take_lanes,
                              path + "/data/take_lanes", [&](Span element, std::size_t index) {
                                  return walk_take_lane(element, path + "/data/take_lanes/" +
                                                                     std::to_string(index));
                              });
    }

    // Preflight bounds a document's size; it does not re-validate every field,
    // which the decoder does against the registry. Checking the envelope keeps
    // an array of the wrong element type from being counted as modulation.
    bool walk_modulation_entry(Span value, std::string_view expected_type,
                               const std::string& path) {
        std::string type;
        std::uint32_t version = 0;
        Span data;
        bool valid_shape = false;
        if (!envelope(value, type, version, data, valid_shape))
            return false;
        if (type != expected_type || !require_structural_shape(valid_shape, version, path,
                                                               value.begin, 1, 1)) {
            if (!has_error_)
                set_error(PersistenceErrorCode::InvalidSchema, value.begin, 0, 0, path);
            return false;
        }
        return true;
    }

    bool walk_take_lane(Span value, const std::string& path) {
        std::string type;
        std::uint32_t version = 0;
        Span data;
        bool valid_shape = false;
        if (!envelope(value, type, version, data, valid_shape))
            return false;
        if (type != "pulp.timeline.take_lane" ||
            !require_structural_shape(valid_shape, version, path, value.begin, 1, 2)) {
            if (!has_error_)
                set_error(PersistenceErrorCode::InvalidSchema, value.begin, 0, 0, path);
            return false;
        }
        const auto data_path = path + "/data";
        if (!require_member(data, "id", StringShape, data_path) ||
            !require_member(data, "name", StringShape, data_path) ||
            !require_member(data, "takes", ArrayShape, data_path))
            return false;
        Span takes;
        bool has_takes = false;
        if (!member(data, "takes", takes, has_takes) || !has_takes)
            return false;
        if (!governed_array(takes, counts_.takes, limits_.max_takes, data_path + "/takes",
                            [&](Span element, std::size_t index) {
                                return walk_take(element,
                                                 data_path + "/takes/" + std::to_string(index));
                            }))
            return false;
        Span comp;
        bool has_comp = false;
        if (!member(data, "comp_segments", comp, has_comp))
            return false;
        if ((version == 2) != has_comp) {
            set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0,
                      data_path + "/comp_segments");
            return false;
        }
        return !has_comp ||
               governed_array(
                   comp, counts_.take_comp_segments, limits_.max_take_comp_segments,
                   data_path + "/comp_segments", [&](Span segment, std::size_t index) {
                       const auto segment_path =
                           data_path + "/comp_segments/" + std::to_string(index);
                       return require_member(segment, "sample_count", StringShape, segment_path) &&
                              require_member(segment, "sample_rate", ObjectShape, segment_path) &&
                              require_member(segment, "start", StringShape, segment_path) &&
                              require_member(segment, "take_id", StringShape, segment_path);
                   });
    }

    bool walk_take(Span value, const std::string& path) {
        EnvelopeView take;
        if (!structural_envelope(value, "pulp.timeline.take", path, take))
            return false;
        const auto data_path = path + "/data";
        return require_member(take.data, "asset_id", StringShape, data_path) &&
               require_member(take.data, "frame_count", StringShape, data_path) &&
               require_member(take.data, "id", StringShape, data_path) &&
               require_member(take.data, "placement_start", StringShape, data_path) &&
               require_member(take.data, "sample_rate", ObjectShape, data_path) &&
               require_member(take.data, "source_start", StringShape, data_path);
    }

    bool walk_automation_lane(Span value, const std::string& path) {
        std::string type;
        std::uint32_t version = 0;
        Span data;
        bool valid_shape = false;
        if (!envelope(value, type, version, data, valid_shape))
            return false;
        if (type != "pulp.timeline.automation_lane" ||
            !require_structural_shape(valid_shape, version, path, value.begin)) {
            if (!has_error_)
                set_error(PersistenceErrorCode::InvalidSchema, value.begin, 0, 0, path);
            return false;
        }
        const auto data_path = path + "/data";
        if (!require_member(data, "id", StringShape, data_path) ||
            !require_member(data, "points", ArrayShape, data_path,
                            PersistenceErrorCode::MissingField) ||
            !require_member(data, "target", ObjectShape, data_path))
            return false;
        Span points;
        Span target;
        bool has_points = false;
        bool has_target = false;
        if (!member(data, "points", points, has_points) ||
            !member(data, "target", target, has_target) || !has_points || !has_target)
            return false;
        if (!governed_array(
                points, counts_.automation_points, limits_.max_automation_points,
                data_path + "/points", [&](Span point, std::size_t index) {
                    const auto point_path = data_path + "/points/" + std::to_string(index);
                    return require_member(point, "curvature_bits", StringShape, point_path) &&
                           require_member(point, "id", StringShape, point_path) &&
                           require_member(point, "interpolation", StringShape, point_path) &&
                           require_member(point, "position_ticks", StringShape, point_path) &&
                           require_member(point, "value_bits", StringShape, point_path);
                }))
            return false;
        EnvelopeView target_envelope;
        if (!envelope(target, target_envelope.type, target_envelope.version, target_envelope.data,
                      target_envelope.valid_shape))
            return false;
        // Each target kind declares its own envelope; one that names neither is
        // refused here rather than being read as the other kind downstream.
        const bool device_target =
            target_envelope.type == "pulp.timeline.automation_target.device_parameter";
        const bool mixer_target =
            target_envelope.type == "pulp.timeline.automation_target.track_mixer";
        if ((!device_target && !mixer_target) ||
            !require_structural_shape(target_envelope.valid_shape, target_envelope.version,
                                      data_path + "/target", target.begin)) {
            if (!has_error_)
                set_error(PersistenceErrorCode::InvalidSchema, target.begin, 0, 0,
                          data_path + "/target");
            return false;
        }
        if (mixer_target)
            return require_member(target_envelope.data, "parameter", StringShape,
                                  data_path + "/target/data");
        return require_member(target_envelope.data, "device_placement_id", StringShape,
                              data_path + "/target/data") &&
               require_member(target_envelope.data, "parameter_id", NumberShape,
                              data_path + "/target/data");
    }

    bool walk_device_placement(Span value, const std::string& path) {
        std::string type;
        std::uint32_t version = 0;
        Span data;
        bool valid_shape = false;
        if (!envelope(value, type, version, data, valid_shape))
            return false;
        if (type != "pulp.timeline.device_placement") {
            set_error(PersistenceErrorCode::InvalidSchema, value.begin, 0, 0, path);
            return false;
        }
        if (!require_structural_shape(valid_shape, version, path, value.begin, 1, 2))
            return false;
        const auto data_path = path + "/data";
        if (!require_member(data, "id", StringShape, data_path))
            return false;
        if (version == 1)
            return forbid_members(data,
                                  {"binding_key", "bypassed", "device_kind", "position",
                                   "slot_kind", "state_ref", "wet_dry_bits"},
                                  data_path);
        if (!require_member(data, "binding_key", StringShape, data_path) ||
            !require_member(data, "bypassed", BooleanShape, data_path) ||
            !require_member(data, "device_kind", StringShape, data_path) ||
            !require_member(data, "position", StringShape, data_path) ||
            !require_member(data, "slot_kind", StringShape, data_path) ||
            !require_member(data, "wet_dry_bits", NumberShape, data_path))
            return false;
        Span state;
        bool has_state = false;
        if (!member(data, "state_ref", state, has_state))
            return false;
        if (has_state && !has_shape(state, StringShape)) {
            set_error(PersistenceErrorCode::InvalidSchema, state.begin, 0, 0,
                      data_path + "/state_ref");
            return false;
        }
        return true;
    }

    bool walk_clip(Span value, const std::string& path) {
        std::string type;
        std::uint32_t version = 0;
        Span data;
        bool valid_shape = false;
        if (!envelope(value, type, version, data, valid_shape))
            return false;
        if (type != detail::clip_schema_policy.type_name) {
            set_error(PersistenceErrorCode::InvalidSchema, value.begin, 0, 0, path);
            return false;
        }
        if (!require_structural_shape(valid_shape, version, path, value.begin,
                                      detail::clip_schema_policy.oldest_readable_version,
                                      detail::clip_schema_policy.current_version))
            return false;
        const auto clip_version = version;
        const auto data_path = path + "/data";
        std::array requested{
            detail::JsonSpanMember{"content"},
            detail::JsonSpanMember{"fade_shape"},
            detail::JsonSpanMember{"id"},
            detail::JsonSpanMember{"time_conform"},
            detail::JsonSpanMember{"time_range"},
        };
        if (!members(data, requested) ||
            !require_shape(requested[2], StringShape, data.begin, data_path) ||
            !require_shape(requested[4], ObjectShape, data.begin, data_path))
            return false;
        if (detail::clip_schema_policy.requires_time_conform(clip_version)) {
            if (!require_shape(requested[3], StringShape, data.begin, data_path))
                return false;
        } else if (requested[3].found) {
            set_error(PersistenceErrorCode::InvalidSchema, requested[3].span.begin, 0, 0,
                      data_path + "/time_conform");
            return false;
        }
        if (detail::clip_schema_policy.requires_fade_shape(clip_version)) {
            if (!require_shape(requested[1], StringShape, data.begin, data_path))
                return false;
        } else if (requested[1].found) {
            set_error(PersistenceErrorCode::InvalidSchema, requested[1].span.begin, 0, 0,
                      data_path + "/fade_shape");
            return false;
        }
        if (!requested[0].found) {
            set_error(PersistenceErrorCode::InvalidSchema, data.begin, 0, 0,
                      path + "/data/content");
            return false;
        }
        const auto content = requested[0].span;
        std::string content_type;
        Span content_data;
        if (!envelope(content, content_type, version, content_data, valid_shape))
            return false;
        if (!valid_shape) {
            set_error(PersistenceErrorCode::InvalidSchema, content.begin, 0, 0,
                      path + "/data/content");
            return false;
        }
        if (content_type == "pulp.timeline.content.empty" && version == 1)
            return true;
        if (content_type == "pulp.timeline.content.media" && version == 1) {
            const auto content_path = path + "/data/content/data";
            return require_member(content_data, "asset_id", StringShape, content_path) &&
                   require_member(content_data, "frame_count", StringShape, content_path) &&
                   require_member(content_data, "source_start", StringShape, content_path);
        }
        if (content_type == "pulp.timeline.content.sequence_ref" && version == 1) {
            const auto content_path = path + "/data/content/data";
            return require_member(content_data, "sequence_id", StringShape, content_path) &&
                   require_member(content_data, "source_start", StringShape, content_path);
        }
        const bool is_notes = content_type == "pulp.timeline.content.notes";
        if (!is_notes || version > 3 || version == 0) {
            const auto* schema =
                registry_ ? registry_->find(SchemaDomain::Content, content_type) : nullptr;
            const auto raw_size = content.end - content.begin;
            if (registry_ && (!schema || version > schema->current_version) &&
                raw_size > limits_.max_opaque_bytes) {
                set_error(PersistenceErrorCode::LimitExceeded, content.begin, raw_size,
                          limits_.max_opaque_bytes, path + "/data/content");
                return false;
            }
            return true;
        }
        Span notes;
        bool has_notes = false;
        if (!member(content_data, "notes", notes, has_notes))
            return false;
        if (!has_notes) {
            set_error(PersistenceErrorCode::InvalidSchema, content_data.begin, 0, 0,
                      path + "/data/content/data/notes");
            return false;
        }
        // The lane container arrived with v3, so an older envelope must still
        // preflight without it — the migration is what adds the member.
        if (version >= 3) {
            const auto content_path = path + "/data/content/data";
            if (!require_member(content_data, "lanes", ArrayShape, content_path))
                return false;
            Span lanes;
            bool has_lanes = false;
            if (!member(content_data, "lanes", lanes, has_lanes))
                return false;
            if (!governed_array(
                    lanes, counts_.midi_lanes, limits_.max_midi_lanes, content_path + "/lanes",
                    [&](Span lane, std::size_t lane_index) {
                        const auto lane_path =
                            content_path + "/lanes/" + std::to_string(lane_index);
                        if (!has_shape(lane, ObjectShape)) {
                            set_error(PersistenceErrorCode::InvalidSchema, lane.begin, 0, 0,
                                      lane_path);
                            return false;
                        }
                        if (!require_member(lane, "bank", NumberShape, lane_path) ||
                            !require_member(lane, "channel", NumberShape, lane_path) ||
                            !require_member(lane, "group", NumberShape, lane_path) ||
                            !require_member(lane, "id", StringShape, lane_path) ||
                            !require_member(lane, "index", NumberShape, lane_path) ||
                            !require_member(lane, "points", ArrayShape, lane_path) ||
                            !require_member(lane, "status", NumberShape, lane_path))
                            return false;
                        Span points;
                        bool has_points = false;
                        if (!member(lane, "points", points, has_points))
                            return false;
                        return governed_array(
                            points, counts_.midi_lane_points, limits_.max_midi_lane_points,
                            lane_path + "/points", [&](Span point, std::size_t point_index) {
                                const auto point_path =
                                    lane_path + "/points/" + std::to_string(point_index);
                                if (!has_shape(point, ObjectShape)) {
                                    set_error(PersistenceErrorCode::InvalidSchema, point.begin, 0,
                                              0, point_path);
                                    return false;
                                }
                                return require_member(point, "id", StringShape, point_path) &&
                                       require_member(point, "position_ticks", StringShape,
                                                      point_path) &&
                                       require_member(point, "value", NumberShape, point_path);
                            });
                    }))
                return false;
        }
        // The modifier companion array arrived with v2, so a v1 envelope must
        // still preflight without it — the migration is what adds the members.
        if (version >= 2) {
            const auto content_path = path + "/data/content/data";
            if (!require_member(content_data, "modifier_seed", StringShape, content_path) ||
                !require_member(content_data, "modifiers", ArrayShape, content_path))
                return false;
            Span modifiers;
            bool has_modifiers = false;
            if (!member(content_data, "modifiers", modifiers, has_modifiers))
                return false;
            std::size_t modifier_count = 0;
            if (!governed_array(
                    modifiers, modifier_count, limits_.max_notes, content_path + "/modifiers",
                    [&](Span modifier, std::size_t index) {
                        const auto modifier_path =
                            content_path + "/modifiers/" + std::to_string(index);
                        if (!has_shape(modifier, ObjectShape)) {
                            set_error(PersistenceErrorCode::InvalidSchema, modifier.begin, 0, 0,
                                      modifier_path);
                            return false;
                        }
                        return require_member(modifier, "condition", StringShape, modifier_path) &&
                               require_member(modifier, "condition_offset", NumberShape,
                                              modifier_path) &&
                               require_member(modifier, "condition_period", NumberShape,
                                              modifier_path) &&
                               require_member(modifier, "note_id", StringShape, modifier_path) &&
                               require_member(modifier, "probability", NumberShape,
                                              modifier_path) &&
                               require_member(modifier, "ratchet_count", NumberShape,
                                              modifier_path);
                    }))
                return false;
        }
        return governed_array(
            notes, counts_.notes, limits_.max_notes, path + "/data/content/data/notes",
            [&](Span note, std::size_t index) {
                const auto note_path = path + "/data/content/data/notes/" + std::to_string(index);
                if (!has_shape(note, ObjectShape)) {
                    set_error(PersistenceErrorCode::InvalidSchema, note.begin, 0, 0, note_path);
                    return false;
                }
                return require_member(note, "id", StringShape, note_path) &&
                       require_member(note, "start_ticks", StringShape, note_path) &&
                       require_member(note, "duration_ticks", StringShape, note_path) &&
                       require_member(note, "velocity", NumberShape, note_path) &&
                       require_member(note, "pitch", NumberShape, note_path) &&
                       require_member(note, "channel", NumberShape, note_path);
            });
    }
};

} // namespace
runtime::Result<StructuralPreflightSuccess, PersistenceError>
preflight_timeline_structure(std::string_view json, const DecodeLimits& limits) {
    if (json.size() > limits.max_input_bytes)
        return fail<StructuralPreflightSuccess>(PersistenceErrorCode::LimitExceeded, 0, json.size(),
                                                limits.max_input_bytes);
    return StructuralScanner(json, limits).run();
}
runtime::Result<ProjectSnapshotSummary, PersistenceError>
peek_project_summary(std::string_view json, const SchemaRegistry& registry,
                     const DecodeLimits& limits) {
    if (const auto invalid = detail::validate_structural_registry(registry))
        return fail<ProjectSnapshotSummary>(*invalid, 0, 0, 0, "/");
    if (json.size() > limits.max_input_bytes)
        return fail<ProjectSnapshotSummary>(PersistenceErrorCode::LimitExceeded, 0, json.size(),
                                            limits.max_input_bytes);
    return StructuralScanner(json, limits, &registry).peek();
}
} // namespace pulp::timeline
