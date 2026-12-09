#include <pulp/timeline/schema_registry.hpp>

#include "asset_schema_migrations.hpp"
#include "asset_schema_policy.hpp"
#include "clip_schema_migrations.hpp"
#include "clip_schema_policy.hpp"
#include "device_placement_schema_migrations.hpp"
#include "note_content_schema_migrations.hpp"
#include "project_schema_migrations.hpp"
#include "project_schema_policy.hpp"
#include "sequence_schema_migrations.hpp"
#include "sequence_schema_policy.hpp"
#include "take_lane_schema_migrations.hpp"
#include "track_schema_migrations.hpp"
#include "track_schema_policy.hpp"

#include <algorithm>
#include <limits>

namespace pulp::timeline {

bool BoundedJsonSink::append(std::string_view bytes) {
    if (failed_)
        return false;
    if (bytes.size() > remaining()) {
        failed_ = true;
        const auto room = std::numeric_limits<std::uint64_t>::max() - output_.size();
        attempted_ = bytes.size() > room ? std::numeric_limits<std::uint64_t>::max()
                                         : output_.size() + bytes.size();
        return false;
    }
    output_.append(bytes);
    return true;
}

PersistenceError BoundedJsonSink::error(std::string path) const {
    return PersistenceError{overflow_code_, 0, attempted_, maximum_, std::move(path)};
}

namespace {

template <typename T>
runtime::Result<T, SchemaError> schema_fail(SchemaErrorCode code, std::string type_name,
                                            std::uint32_t version = 0) {
    return runtime::Result<T, SchemaError>(
        runtime::Err(SchemaError{code, std::move(type_name), version}));
}

template <typename T>
runtime::Result<T, PersistenceError> persistence_fail(PersistenceErrorCode code) {
    return runtime::Result<T, PersistenceError>(runtime::Err(PersistenceError{code}));
}

bool migration_less(const MigrationStep& lhs, const MigrationStep& rhs) noexcept {
    return lhs.from_version < rhs.from_version;
}

bool validate_steps(std::vector<MigrationStep>& steps, bool upgrading,
                    std::uint32_t current_version) {
    std::sort(steps.begin(), steps.end(), migration_less);
    for (std::size_t index = 0; index < steps.size(); ++index) {
        const auto& step = steps[index];
        if (!step.migrate)
            return false;
        if (step.from_version == 0 || step.to_version == 0 || step.from_version > current_version ||
            step.to_version > current_version)
            return false;
        if (upgrading ? step.to_version != step.from_version + 1
                      : step.from_version != step.to_version + 1)
            return false;
        if (index != 0 && steps[index - 1].from_version == step.from_version)
            return false;
    }
    return true;
}

const MigrationStep* find_step(const std::vector<MigrationStep>& steps,
                               std::uint32_t from) noexcept {
    const auto found = std::lower_bound(
        steps.begin(), steps.end(), from,
        [](const MigrationStep& step, std::uint32_t value) { return step.from_version < value; });
    return found != steps.end() && found->from_version == from ? &*found : nullptr;
}

TypeSchema builtin(std::string name, SchemaDomain domain, std::initializer_list<FieldSchema> fields,
                   std::uint32_t version = 1) {
    TypeSchema schema;
    schema.type_name = std::move(name);
    schema.domain = domain;
    schema.current_version = version;
    schema.fields.assign(fields.begin(), fields.end());
    return schema;
}

} // namespace

struct SchemaRegistry::Impl {
    std::vector<TypeSchema> types;
};

const TypeSchema* SchemaRegistry::find(SchemaDomain domain,
                                       std::string_view type_name) const noexcept {
    if (!impl_)
        return nullptr;
    const auto found =
        std::lower_bound(impl_->types.begin(), impl_->types.end(), std::pair(domain, type_name),
                         [](const TypeSchema& schema, const auto& wanted) {
                             if (schema.domain != wanted.first)
                                 return schema.domain < wanted.first;
                             return schema.type_name < wanted.second;
                         });
    return found != impl_->types.end() && found->domain == domain && found->type_name == type_name
               ? &*found
               : nullptr;
}

std::span<const TypeSchema> SchemaRegistry::types() const noexcept {
    return impl_ ? std::span<const TypeSchema>(impl_->types) : std::span<const TypeSchema>();
}

runtime::Result<std::string, PersistenceError>
SchemaRegistry::encode_registered(SchemaDomain domain, const SchemaIdentity& identity,
                                  const std::shared_ptr<const void>& value,
                                  std::size_t maximum_bytes) const {
    const auto* schema = find(domain, identity.type_name);
    if (!schema || !schema->codec.encode || identity.version != schema->current_version)
        return persistence_fail<std::string>(PersistenceErrorCode::InvalidSchema);
    BoundedJsonSink sink(maximum_bytes, PersistenceErrorCode::OutputLimitExceeded);
    auto encoded = schema->codec.encode(value, sink, schema->codec.context.get());
    if (sink.failed())
        return runtime::Result<std::string, PersistenceError>(runtime::Err(sink.error()));
    if (!encoded)
        return runtime::Result<std::string, PersistenceError>(runtime::Err(encoded.error()));
    return runtime::Result<std::string, PersistenceError>(
        runtime::Ok(std::string(sink.stored_output())));
}

runtime::Result<RegisteredContent, PersistenceError>
SchemaRegistry::create_registered_no_owned_ids(const SchemaIdentity& identity,
                                               std::shared_ptr<const void> value,
                                               std::size_t maximum_bytes) const {
    const auto* schema = find(SchemaDomain::Content, identity.type_name);
    if (!schema || identity.version != schema->current_version || !value || !schema->codec.encode ||
        !schema->codec.retained_size)
        return persistence_fail<RegisteredContent>(PersistenceErrorCode::InvalidSchema);
    auto encoded = encode_registered(SchemaDomain::Content, identity, value, maximum_bytes);
    if (!encoded)
        return runtime::Result<RegisteredContent, PersistenceError>(runtime::Err(encoded.error()));
    DecodeLimits limits;
    limits.max_input_bytes = maximum_bytes;
    auto parsed = parse_json(encoded.value(), limits);
    if (!parsed || parsed.value()->root().kind != JsonValue::Kind::Object)
        return persistence_fail<RegisteredContent>(PersistenceErrorCode::InvalidSchema);
    auto canonical = canonicalize_json(parsed.value()->root());
    if (!canonical || canonical.value().size() > maximum_bytes)
        return persistence_fail<RegisteredContent>(PersistenceErrorCode::OutputLimitExceeded);
    const auto payload_bytes = schema->codec.retained_size(value, schema->codec.context.get());
    const auto retained =
        payload_bytes > std::numeric_limits<std::size_t>::max() - canonical.value().size()
            ? std::numeric_limits<std::size_t>::max()
            : payload_bytes + canonical.value().size();
    return runtime::Ok(RegisteredContent(identity, std::move(value), std::move(canonical).value(),
                                         retained, impl_));
}

runtime::Result<std::string, PersistenceError>
SchemaRegistry::migrate(SchemaDomain domain, std::string_view type_name,
                        std::uint32_t source_version, std::uint32_t target_version,
                        std::string_view source_envelope, const DecodeLimits& limits) const {
    if (source_envelope.size() > limits.max_input_bytes)
        return persistence_fail<std::string>(PersistenceErrorCode::LimitExceeded);
    const auto* schema = find(domain, type_name);
    if (!schema)
        return persistence_fail<std::string>(PersistenceErrorCode::InvalidSchema);
    auto initial = parse_json(source_envelope, limits);
    if (!initial)
        return runtime::Result<std::string, PersistenceError>(runtime::Err(initial.error()));
    auto initial_envelope =
        validate_exact_envelope(initial.value()->root(), type_name, source_version, "",
                                PersistenceErrorCode::InvalidSchema);
    if (!initial_envelope)
        return persistence_fail<std::string>(PersistenceErrorCode::InvalidSchema);
    if (source_version == target_version)
        return runtime::Result<std::string, PersistenceError>(
            runtime::Ok(std::string(source_envelope)));

    std::string current(source_envelope);
    auto version = source_version;
    std::size_t steps = 0;
    while (version != target_version) {
        if (++steps > limits.max_migration_steps)
            return persistence_fail<std::string>(PersistenceErrorCode::LimitExceeded);
        const auto& candidates = version < target_version ? schema->upgrades : schema->downgrades;
        const auto* step = find_step(candidates, version);
        if (!step || (version < target_version ? step->to_version > target_version
                                               : step->to_version < target_version))
            return persistence_fail<std::string>(PersistenceErrorCode::MigrationPathMissing);
        BoundedJsonSink sink(limits.max_input_bytes, PersistenceErrorCode::LimitExceeded);
        auto migrated = step->migrate(current, sink, step->context.get());
        if (sink.failed())
            return runtime::Result<std::string, PersistenceError>(runtime::Err(sink.error()));
        if (!migrated)
            return runtime::Result<std::string, PersistenceError>(runtime::Err(migrated.error()));
        std::string next(sink.stored_output());
        auto parsed = parse_json(next, limits);
        if (!parsed)
            return persistence_fail<std::string>(PersistenceErrorCode::MigrationFailed);
        auto next_envelope =
            validate_exact_envelope(parsed.value()->root(), type_name, step->to_version, "",
                                    PersistenceErrorCode::MigrationFailed);
        if (!next_envelope)
            return persistence_fail<std::string>(PersistenceErrorCode::MigrationFailed);
        current = std::move(next);
        version = step->to_version;
    }
    return runtime::Result<std::string, PersistenceError>(runtime::Ok(std::move(current)));
}

runtime::Result<SchemaRegistration, SchemaError>
SchemaRegistryBuilder::register_type(TypeSchema schema) {
    if (!SchemaIdentity{schema.type_name, schema.current_version}.valid())
        return schema_fail<SchemaRegistration>(SchemaErrorCode::InvalidIdentity, schema.type_name,
                                               schema.current_version);
    const auto codec_members = static_cast<unsigned>(schema.codec.decode != nullptr) +
                               static_cast<unsigned>(schema.codec.encode != nullptr) +
                               static_cast<unsigned>(schema.codec.retained_size != nullptr);
    if (codec_members != 0 && codec_members != 3)
        return schema_fail<SchemaRegistration>(SchemaErrorCode::InvalidCodec, schema.type_name,
                                               schema.current_version);
    for (const auto& existing : types_)
        if (existing.domain == schema.domain && existing.type_name == schema.type_name)
            return schema_fail<SchemaRegistration>(SchemaErrorCode::DuplicateType, schema.type_name,
                                                   schema.current_version);
    std::sort(schema.fields.begin(), schema.fields.end(),
              [](const FieldSchema& lhs, const FieldSchema& rhs) { return lhs.name < rhs.name; });
    if (std::any_of(schema.fields.begin(), schema.fields.end(),
                    [](const FieldSchema& field) { return field.name.empty(); }))
        return schema_fail<SchemaRegistration>(SchemaErrorCode::InvalidIdentity, schema.type_name,
                                               schema.current_version);
    if (std::adjacent_find(schema.fields.begin(), schema.fields.end(),
                           [](const FieldSchema& lhs, const FieldSchema& rhs) {
                               return lhs.name == rhs.name;
                           }) != schema.fields.end())
        return schema_fail<SchemaRegistration>(SchemaErrorCode::DuplicateField, schema.type_name,
                                               schema.current_version);
    if (!validate_steps(schema.upgrades, true, schema.current_version) ||
        !validate_steps(schema.downgrades, false, schema.current_version))
        return schema_fail<SchemaRegistration>(SchemaErrorCode::InvalidMigration, schema.type_name,
                                               schema.current_version);
    types_.push_back(std::move(schema));
    return runtime::Result<SchemaRegistration, SchemaError>(runtime::Ok(SchemaRegistration{}));
}

runtime::Result<SchemaRegistry, SchemaError> SchemaRegistryBuilder::build() && {
    std::sort(types_.begin(), types_.end(), [](const TypeSchema& lhs, const TypeSchema& rhs) {
        if (lhs.domain != rhs.domain)
            return lhs.domain < rhs.domain;
        return lhs.type_name < rhs.type_name;
    });
    auto impl = std::make_shared<SchemaRegistry::Impl>();
    impl->types = std::move(types_);
    return runtime::Result<SchemaRegistry, SchemaError>(
        runtime::Ok(SchemaRegistry(std::move(impl))));
}

runtime::Result<SchemaRegistration, SchemaError>
register_builtin_timeline_schemas(SchemaRegistryBuilder& builder) {
    std::vector<TypeSchema> schemas;
    auto project =
        builtin(std::string(detail::project_schema_policy.type_name), SchemaDomain::Document,
                {{"assets", SchemaValueKind::Array},
                 {"id", SchemaValueKind::U64String},
                 {"identities", SchemaValueKind::Array, false},
                 {"meter_map", SchemaValueKind::Array, false},
                 {"name", SchemaValueKind::String},
                 {"next_item_id", SchemaValueKind::U64String},
                 {"root_sequence_id", SchemaValueKind::U64String},
                 {"sequences", SchemaValueKind::Array},
                 {"session_start", SchemaValueKind::Object, false},
                 {"tempo_map", SchemaValueKind::Array, false},
                 {"tuning", SchemaValueKind::Object, false, "pulp.timeline.tuning"}},
                detail::project_schema_policy.current_version);
    project.upgrades.push_back({1, 2, {}, detail::migrate_project_v1_to_v2});
    project.upgrades.push_back({2, 3, {}, detail::migrate_project_v2_to_v3});
    project.downgrades.push_back({2, 1, {}, detail::migrate_project_v2_to_v1});
    project.downgrades.push_back({3, 2, {}, detail::migrate_project_v3_to_v2});
    schemas.push_back(std::move(project));
    auto asset = builtin(std::string(detail::asset_schema_policy.type_name), SchemaDomain::Document,
                         {{"content_hash", SchemaValueKind::String},
                          {"frame_count", SchemaValueKind::U64String},
                          {"id", SchemaValueKind::U64String},
                          {"locators", SchemaValueKind::Array},
                          {"loop_info", SchemaValueKind::Object, false},
                          {"name", SchemaValueKind::String},
                          {"representations", SchemaValueKind::Array},
                          {"sample_rate", SchemaValueKind::Object},
                          {"storage_policy", SchemaValueKind::String}},
                         detail::asset_schema_policy.current_version);
    asset.upgrades.push_back({1, 2, {}, detail::migrate_asset_v1_to_v2});
    asset.downgrades.push_back({2, 1, {}, detail::migrate_asset_v2_to_v1});
    schemas.push_back(std::move(asset));
    schemas.push_back(builtin("pulp.timeline.asset_representation",
                              SchemaDomain::AssetRepresentation,
                              {{"content_hash", SchemaValueKind::String},
                               {"locators", SchemaValueKind::Array},
                               {"role", SchemaValueKind::String},
                               {"storage_policy", SchemaValueKind::String}}));
    auto sequence =
        builtin(std::string(detail::sequence_schema_policy.type_name), SchemaDomain::Document,
                {{"absolute_duration", SchemaValueKind::Object},
                 {"chord_scale_lane", SchemaValueKind::Array},
                 {"dynamics_lane", SchemaValueKind::Array},
                 {"groove", SchemaValueKind::Object, true, "pulp.timeline.groove_template"},
                 {"id", SchemaValueKind::U64String},
                 {"markers", SchemaValueKind::Array},
                 {"musical_duration", SchemaValueKind::I64String},
                 {"name", SchemaValueKind::String},
                 {"regions", SchemaValueKind::Array},
                 {"scenes", SchemaValueKind::Array},
                 {"track_order", SchemaValueKind::Array},
                 {"tracks", SchemaValueKind::Array}},
                detail::sequence_schema_policy.current_version);
    sequence.upgrades.push_back({1, 2, {}, detail::migrate_sequence_v1_to_v2});
    sequence.upgrades.push_back({2, 3, {}, detail::migrate_sequence_v2_to_v3});
    sequence.upgrades.push_back({3, 4, {}, detail::migrate_sequence_v3_to_v4});
    sequence.upgrades.push_back({4, 5, {}, detail::migrate_sequence_v4_to_v5});
    sequence.upgrades.push_back({5, 6, {}, detail::migrate_sequence_v5_to_v6});
    sequence.upgrades.push_back({6, 7, {}, detail::migrate_sequence_v6_to_v7});
    sequence.upgrades.push_back({7, 8, {}, detail::migrate_sequence_v7_to_v8});
    sequence.downgrades.push_back({2, 1, {}, detail::migrate_sequence_v2_to_v1});
    sequence.downgrades.push_back({3, 2, {}, detail::migrate_sequence_v3_to_v2});
    sequence.downgrades.push_back({4, 3, {}, detail::migrate_sequence_v4_to_v3});
    sequence.downgrades.push_back({5, 4, {}, detail::migrate_sequence_v5_to_v4});
    sequence.downgrades.push_back({6, 5, {}, detail::migrate_sequence_v6_to_v5});
    sequence.downgrades.push_back({7, 6, {}, detail::migrate_sequence_v7_to_v6});
    sequence.downgrades.push_back({8, 7, {}, detail::migrate_sequence_v8_to_v7});
    schemas.push_back(std::move(sequence));
    schemas.push_back(builtin("pulp.timeline.groove_template", SchemaDomain::Document,
                              {{"name", SchemaValueKind::String},
                               {"step", SchemaValueKind::I64String},
                               {"steps", SchemaValueKind::Array, true, "pulp.timeline.groove_step"},
                               {"swing_denominator", SchemaValueKind::I64String},
                               {"swing_grid", SchemaValueKind::I64String},
                               {"swing_numerator", SchemaValueKind::I64String},
                               {"timing_strength", SchemaValueKind::U32},
                               {"velocity_strength", SchemaValueKind::U32}}));
    schemas.push_back(builtin(
        "pulp.timeline.groove_step", SchemaDomain::Document,
        {{"timing_offset", SchemaValueKind::I64String}, {"velocity_scale", SchemaValueKind::U32}}));
    schemas.push_back(builtin("pulp.timeline.chord_scale_event", SchemaDomain::Document,
                              {{"chord_bass", SchemaValueKind::U32},
                               {"chord_extensions", SchemaValueKind::U32},
                               {"chord_quality", SchemaValueKind::String},
                               {"chord_root", SchemaValueKind::U32},
                               {"position", SchemaValueKind::I64String},
                               {"scale_mode", SchemaValueKind::String},
                               {"scale_root", SchemaValueKind::U32},
                               {"voicing", SchemaValueKind::String}}));
    schemas.push_back(builtin("pulp.timeline.marker", SchemaDomain::Document,
                              {{"color", SchemaValueKind::U32, false},
                               {"id", SchemaValueKind::U64String},
                               {"name", SchemaValueKind::String},
                               {"position", SchemaValueKind::I64String}}));
    schemas.push_back(builtin("pulp.timeline.region", SchemaDomain::Document,
                              {{"color", SchemaValueKind::U32, false},
                               {"duration", SchemaValueKind::I64String},
                               {"id", SchemaValueKind::U64String},
                               {"name", SchemaValueKind::String},
                               {"position", SchemaValueKind::I64String},
                               {"role", SchemaValueKind::String}}));
    schemas.push_back(builtin("pulp.timeline.tuning", SchemaDomain::Document,
                              {{"keyboard_map_content", SchemaValueKind::String},
                               {"reference_pitch_millihertz", SchemaValueKind::U32},
                               {"scale_content", SchemaValueKind::String},
                               {"system", SchemaValueKind::String}}));
    schemas.push_back(builtin("pulp.timeline.scene", SchemaDomain::Document,
                              {{"id", SchemaValueKind::U64String},
                               {"name", SchemaValueKind::String},
                               {"slots", SchemaValueKind::Array}}));
    schemas.push_back(builtin("pulp.timeline.slot", SchemaDomain::Document,
                              {{"clip_id", SchemaValueKind::U64String},
                               {"follow", SchemaValueKind::Object},
                               {"id", SchemaValueKind::U64String},
                               {"launch_quantize", SchemaValueKind::Object}}));
    schemas.push_back(builtin("pulp.timeline.track_mixer", SchemaDomain::Document,
                              {{"gain_linear_bits", SchemaValueKind::U64String},
                               {"muted", SchemaValueKind::Boolean, false},
                               {"pan_bits", SchemaValueKind::U64String},
                               {"phase_inverted", SchemaValueKind::Boolean, false},
                               {"solo_safe", SchemaValueKind::Boolean, false},
                               {"soloed", SchemaValueKind::Boolean, false}}));
    auto track = builtin(std::string(detail::track_schema_policy.type_name), SchemaDomain::Document,
                         {{"active_take_lane_id", SchemaValueKind::U64String},
                          {"automation_lanes", SchemaValueKind::Array},
                          {"clips", SchemaValueKind::Array},
                          {"device_chain", SchemaValueKind::Array},
                          {"freeze", SchemaValueKind::Object, false},
                          {"id", SchemaValueKind::U64String},
                          {"macros", SchemaValueKind::Array, false},
                          {"mixer", SchemaValueKind::Object, false, "pulp.timeline.track_mixer"},
                          {"modulation_routes", SchemaValueKind::Array, false},
                          {"modulators", SchemaValueKind::Array, false},
                          {"name", SchemaValueKind::String},
                          {"record_armed", SchemaValueKind::Boolean},
                          {"take_lanes", SchemaValueKind::Array},
                          {"tuning", SchemaValueKind::Object, false, "pulp.timeline.tuning"}},
                         detail::track_schema_policy.current_version);
    track.upgrades.push_back({1, 2, {}, detail::migrate_track_v1_to_v2});
    track.upgrades.push_back({2, 3, {}, detail::migrate_track_v2_to_v3});
    track.upgrades.push_back({3, 4, {}, detail::migrate_track_v3_to_v4});
    track.upgrades.push_back({4, 5, {}, detail::migrate_track_v4_to_v5});
    track.upgrades.push_back({5, 6, {}, detail::migrate_track_v5_to_v6});
    track.upgrades.push_back({6, 7, {}, detail::migrate_track_v6_to_v7});
    track.upgrades.push_back({7, 8, {}, detail::migrate_track_v7_to_v8});
    track.upgrades.push_back({8, 9, {}, detail::migrate_track_v8_to_v9});
    track.upgrades.push_back({9, 10, {}, detail::migrate_track_v9_to_v10});
    track.downgrades.push_back({10, 9, {}, detail::migrate_track_v10_to_v9});
    track.downgrades.push_back({9, 8, {}, detail::migrate_track_v9_to_v8});
    track.downgrades.push_back({8, 7, {}, detail::migrate_track_v8_to_v7});
    track.downgrades.push_back({7, 6, {}, detail::migrate_track_v7_to_v6});
    track.downgrades.push_back({6, 5, {}, detail::migrate_track_v6_to_v5});
    track.downgrades.push_back({5, 4, {}, detail::migrate_track_v5_to_v4});
    track.downgrades.push_back({4, 3, {}, detail::migrate_track_v4_to_v3});
    track.downgrades.push_back({3, 2, {}, detail::migrate_track_v3_to_v2});
    track.downgrades.push_back({2, 1, {}, detail::migrate_track_v2_to_v1});
    schemas.push_back(std::move(track));
    schemas.push_back(builtin("pulp.timeline.automation_lane", SchemaDomain::Document,
                              {{"id", SchemaValueKind::U64String},
                               {"points", SchemaValueKind::Array},
                               {"target", SchemaValueKind::Object}}));
    schemas.push_back(builtin("pulp.timeline.automation_target.device_parameter",
                              SchemaDomain::Document,
                              {{"device_placement_id", SchemaValueKind::U64String},
                               {"parameter_id", SchemaValueKind::U32}}));
    schemas.push_back(builtin("pulp.timeline.automation_target.track_mixer", SchemaDomain::Document,
                              {{"parameter", SchemaValueKind::String}}));
    auto device_placement = builtin(
        "pulp.timeline.device_placement", SchemaDomain::Document,
        {{"binding_key", SchemaValueKind::String},
         {"bypassed", SchemaValueKind::Boolean},
         {"device_kind", SchemaValueKind::String},
         {"id", SchemaValueKind::U64String},
         {"position", SchemaValueKind::String},
         {"slot_kind", SchemaValueKind::String},
         {"state_ref", SchemaValueKind::String, false},
         {"wet_dry_bits", SchemaValueKind::U32}},
        2);
    device_placement.upgrades.push_back(
        {1, 2, {}, detail::migrate_device_placement_v1_to_v2});
    device_placement.downgrades.push_back(
        {2, 1, {}, detail::migrate_device_placement_v2_to_v1});
    schemas.push_back(std::move(device_placement));
    schemas.push_back(builtin("pulp.timeline.macro_control", SchemaDomain::Document,
                              {{"id", SchemaValueKind::U64String},
                               {"name", SchemaValueKind::String},
                               {"value_bits", SchemaValueKind::U32}}));
    schemas.push_back(builtin("pulp.timeline.modulation_route", SchemaDomain::Document,
                              {{"depth_bits", SchemaValueKind::U32},
                               {"enabled", SchemaValueKind::Boolean},
                               {"id", SchemaValueKind::U64String},
                               {"source_id", SchemaValueKind::U64String},
                               {"source_kind", SchemaValueKind::String},
                               {"target", SchemaValueKind::Object}}));
    schemas.push_back(builtin("pulp.timeline.modulator", SchemaDomain::Document,
                              {{"id", SchemaValueKind::U64String},
                               {"kind", SchemaValueKind::String},
                               {"name", SchemaValueKind::String}}));
    auto take_lane = builtin("pulp.timeline.take_lane", SchemaDomain::Document,
                             {{"comp_segments", SchemaValueKind::Array},
                              {"id", SchemaValueKind::U64String},
                              {"name", SchemaValueKind::String},
                              {"takes", SchemaValueKind::Array}},
                             2);
    take_lane.upgrades.push_back({1, 2, {}, detail::migrate_take_lane_v1_to_v2});
    take_lane.downgrades.push_back({2, 1, {}, detail::migrate_take_lane_v2_to_v1});
    schemas.push_back(std::move(take_lane));
    schemas.push_back(builtin("pulp.timeline.take", SchemaDomain::Document,
                              {{"asset_id", SchemaValueKind::U64String},
                               {"frame_count", SchemaValueKind::U64String},
                               {"id", SchemaValueKind::U64String},
                               {"placement_start", SchemaValueKind::I64String},
                               {"sample_rate", SchemaValueKind::Object},
                               {"source_start", SchemaValueKind::I64String}}));
    auto clip = builtin(std::string(detail::clip_schema_policy.type_name), SchemaDomain::Document,
                        {{"content", SchemaValueKind::Object},
                         {"fade_in_duration", SchemaValueKind::U64String, false},
                         {"fade_out_duration", SchemaValueKind::U64String, false},
                         {"fade_shape", SchemaValueKind::String},
                         {"gain_linear_bits", SchemaValueKind::U64String, false},
                         {"id", SchemaValueKind::U64String},
                         {"time_conform", SchemaValueKind::String},
                         {"time_range", SchemaValueKind::Object}},
                        detail::clip_schema_policy.current_version);
    clip.upgrades.push_back({1, 2, {}, detail::migrate_clip_v1_to_v2});
    clip.upgrades.push_back({2, 3, {}, detail::migrate_clip_v2_to_v3});
    clip.downgrades.push_back({3, 2, {}, detail::migrate_clip_v3_to_v2});
    clip.downgrades.push_back({2, 1, {}, detail::migrate_clip_v2_to_v1});
    schemas.push_back(std::move(clip));
    schemas.push_back(builtin("pulp.timeline.content.empty", SchemaDomain::Content, {}));
    schemas.push_back(builtin("pulp.timeline.content.media", SchemaDomain::Content,
                              {{"asset_id", SchemaValueKind::U64String},
                               {"frame_count", SchemaValueKind::U64String},
                               {"source_start", SchemaValueKind::I64String}}));
    auto notes = builtin("pulp.timeline.content.notes", SchemaDomain::Content,
                         {{"lanes", SchemaValueKind::Array},
                          {"modifier_seed", SchemaValueKind::U64String},
                          {"modifiers", SchemaValueKind::Array},
                          {"notes", SchemaValueKind::Array}},
                         3);
    notes.upgrades.push_back({1, 2, {}, detail::migrate_note_content_v1_to_v2});
    notes.upgrades.push_back({2, 3, {}, detail::migrate_note_content_v2_to_v3});
    notes.downgrades.push_back({2, 1, {}, detail::migrate_note_content_v2_to_v1});
    notes.downgrades.push_back({3, 2, {}, detail::migrate_note_content_v3_to_v2});
    schemas.push_back(std::move(notes));
    schemas.push_back(builtin("pulp.timeline.content.sequence_ref", SchemaDomain::Content,
                              {{"sequence_id", SchemaValueKind::U64String},
                               {"source_start", SchemaValueKind::I64String}}));
    schemas.push_back(builtin("pulp.timeline.command.insert_clip", SchemaDomain::Command,
                              {{"clip", SchemaValueKind::Object, true, "pulp.timeline.clip"},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.remove_clip", SchemaDomain::Command,
                              {{"clip_id", SchemaValueKind::U64String},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(
        builtin("pulp.timeline.command.insert_automation_lane", SchemaDomain::Command,
                {{"lane", SchemaValueKind::Object, true, "pulp.timeline.automation_lane"},
                 {"sequence_id", SchemaValueKind::U64String},
                 {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.remove_automation_lane", SchemaDomain::Command,
                              {{"lane_id", SchemaValueKind::U64String},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.move_clip", SchemaDomain::Command,
                              {{"clip_id", SchemaValueKind::U64String},
                               {"expected_range", SchemaValueKind::Object},
                               {"replacement_range", SchemaValueKind::Object},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.set_note_velocity", SchemaDomain::Command,
                              {{"clip_id", SchemaValueKind::U64String},
                               {"expected_velocity", SchemaValueKind::U32},
                               {"note_id", SchemaValueKind::U64String},
                               {"replacement_velocity", SchemaValueKind::U32},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    // Every field is required. This type names no envelope written before it
    // existed, so unlike a widened schema it has nothing to keep decoding: an
    // omitted array here is a payload that cannot be paired, not an older
    // spelling of an empty one.
    schemas.push_back(builtin("pulp.timeline.command.set_note_events", SchemaDomain::Command,
                              {{"clip_id", SchemaValueKind::U64String},
                               {"expected", SchemaValueKind::Array},
                               {"replacement", SchemaValueKind::Array},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.insert_notes", SchemaDomain::Command,
                              {{"clip_id", SchemaValueKind::U64String},
                               {"modifiers", SchemaValueKind::Array},
                               {"notes", SchemaValueKind::Array},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.remove_notes", SchemaDomain::Command,
                              {{"clip_id", SchemaValueKind::U64String},
                               {"expected", SchemaValueKind::Array},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    // The modifier arrays are optional at the current version because a command
    // schema has no migration edges to walk: decode gates on exact version
    // equality, so raising the version would reject every envelope already
    // written. An omitted array keeps meaning what it meant before the field
    // existed.
    schemas.push_back(builtin("pulp.timeline.command.replace_note_content", SchemaDomain::Command,
                              {{"clip_id", SchemaValueKind::U64String},
                               {"expected", SchemaValueKind::Array},
                               {"expected_modifiers", SchemaValueKind::Array, false},
                               {"replacement", SchemaValueKind::Array},
                               {"replacement_modifiers", SchemaValueKind::Array, false},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.set_clip_playback_properties",
                              SchemaDomain::Command,
                              {{"clip_id", SchemaValueKind::U64String},
                               {"expected", SchemaValueKind::Object},
                               {"replacement", SchemaValueKind::Object},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(
        builtin("pulp.timeline.command.set_tempo_map", SchemaDomain::Command,
                {{"expected", SchemaValueKind::Array}, {"replacement", SchemaValueKind::Array}}));
    schemas.push_back(
        builtin("pulp.timeline.command.set_meter_map", SchemaDomain::Command,
                {{"expected", SchemaValueKind::Array}, {"replacement", SchemaValueKind::Array}}));
    schemas.push_back(builtin("pulp.timeline.command.create_asset", SchemaDomain::Command,
                              {{"asset", SchemaValueKind::Object, true, "pulp.timeline.asset"}}));
    schemas.push_back(builtin("pulp.timeline.command.remove_asset", SchemaDomain::Command,
                              {{"asset_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.insert_take_lane", SchemaDomain::Command,
                              {{"lane", SchemaValueKind::Object, true, "pulp.timeline.take_lane"},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.remove_take_lane", SchemaDomain::Command,
                              {{"lane_id", SchemaValueKind::U64String},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.insert_take", SchemaDomain::Command,
                              {{"lane_id", SchemaValueKind::U64String},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"take", SchemaValueKind::Object, true, "pulp.timeline.take"},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.remove_take", SchemaDomain::Command,
                              {{"lane_id", SchemaValueKind::U64String},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"take_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.set_record_arm", SchemaDomain::Command,
                              {{"expected", SchemaValueKind::Boolean},
                               {"replacement", SchemaValueKind::Boolean},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.set_active_take_lane", SchemaDomain::Command,
                              {{"expected_lane_id", SchemaValueKind::U64String},
                               {"replacement_lane_id", SchemaValueKind::U64String},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.set_take_comp", SchemaDomain::Command,
                              {{"expected", SchemaValueKind::Array},
                               {"lane_id", SchemaValueKind::U64String},
                               {"replacement", SchemaValueKind::Array},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.set_chord_scale_lane", SchemaDomain::Command,
                              {{"expected", SchemaValueKind::Array},
                               {"replacement", SchemaValueKind::Array},
                               {"sequence_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.set_dynamics_lane", SchemaDomain::Command,
                              {{"expected", SchemaValueKind::Array},
                               {"replacement", SchemaValueKind::Array},
                               {"sequence_id", SchemaValueKind::U64String}}));
    // The lane arrives as one object rather than as loose address members so a
    // caller cannot name half a stream, and the points array carries no chased
    // member: that flag is a derivation receipt the decoder refuses.
    schemas.push_back(
        builtin("pulp.timeline.command.insert_midi_expression_lane", SchemaDomain::Command,
                {{"clip_id", SchemaValueKind::U64String},
                 {"lane", SchemaValueKind::Object},
                 {"sequence_id", SchemaValueKind::U64String},
                 {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(
        builtin("pulp.timeline.command.remove_midi_expression_lane", SchemaDomain::Command,
                {{"clip_id", SchemaValueKind::U64String},
                 {"lane_id", SchemaValueKind::U64String},
                 {"sequence_id", SchemaValueKind::U64String},
                 {"track_id", SchemaValueKind::U64String}}));
    // No address member: this command names a lane by identity and keeps the
    // address that lane already has, so re-addressing a stream is a remove and
    // an insert rather than a point edit.
    schemas.push_back(
        builtin("pulp.timeline.command.set_midi_expression_lane_points", SchemaDomain::Command,
                {{"clip_id", SchemaValueKind::U64String},
                 {"expected", SchemaValueKind::Array},
                 {"lane_id", SchemaValueKind::U64String},
                 {"replacement", SchemaValueKind::Array},
                 {"sequence_id", SchemaValueKind::U64String},
                 {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(
        builtin("pulp.timeline.command.set_groove", SchemaDomain::Command,
                {{"expected", SchemaValueKind::Object, true, "pulp.timeline.groove_template"},
                 {"replacement", SchemaValueKind::Object, true, "pulp.timeline.groove_template"},
                 {"sequence_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.insert_marker", SchemaDomain::Command,
                              {{"marker", SchemaValueKind::Object, true, "pulp.timeline.marker"},
                               {"sequence_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin(
        "pulp.timeline.command.remove_marker", SchemaDomain::Command,
        {{"marker_id", SchemaValueKind::U64String}, {"sequence_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.insert_region", SchemaDomain::Command,
                              {{"region", SchemaValueKind::Object, true, "pulp.timeline.region"},
                               {"sequence_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin(
        "pulp.timeline.command.remove_region", SchemaDomain::Command,
        {{"region_id", SchemaValueKind::U64String}, {"sequence_id", SchemaValueKind::U64String}}));
    // Both sides carry the whole region, role included, because the gate this
    // command declares is on the value and not on one member of it.
    schemas.push_back(builtin("pulp.timeline.command.set_region", SchemaDomain::Command,
                              {{"expected", SchemaValueKind::Object, true, "pulp.timeline.region"},
                               {"replacement", SchemaValueKind::Object, true,
                                "pulp.timeline.region"},
                               {"sequence_id", SchemaValueKind::U64String}}));
    // A tuning member is optional on both sides, spelled exactly as the project
    // and track document schemas spell the same field: absent means the document
    // states no tuning, which is a different claim from stating equal
    // temperament, so a required member with a default would lose it.
    schemas.push_back(
        builtin("pulp.timeline.command.set_project_tuning", SchemaDomain::Command,
                {{"expected", SchemaValueKind::Object, false, "pulp.timeline.tuning"},
                 {"replacement", SchemaValueKind::Object, false, "pulp.timeline.tuning"}}));
    schemas.push_back(
        builtin("pulp.timeline.command.set_track_tuning", SchemaDomain::Command,
                {{"expected", SchemaValueKind::Object, false, "pulp.timeline.tuning"},
                 {"replacement", SchemaValueKind::Object, false, "pulp.timeline.tuning"},
                 {"sequence_id", SchemaValueKind::U64String},
                 {"track_id", SchemaValueKind::U64String}}));
    // Both the modulator and the macro commands carry the whole item on the
    // wire, referencing the document schema that already spells it, so a
    // command and a document never disagree about what a modulator is.
    schemas.push_back(
        builtin("pulp.timeline.command.insert_modulator", SchemaDomain::Command,
                {{"modulator", SchemaValueKind::Object, true, "pulp.timeline.modulator"},
                 {"sequence_id", SchemaValueKind::U64String},
                 {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.remove_modulator", SchemaDomain::Command,
                              {{"modulator_id", SchemaValueKind::U64String},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    // The identity rides its own member as well as both sides of the gate. A
    // decoder that finds the three disagreeing refuses, because a Modify that
    // relocates identity is a removal and a creation wearing a signature that
    // declares neither.
    schemas.push_back(
        builtin("pulp.timeline.command.set_modulator", SchemaDomain::Command,
                {{"expected", SchemaValueKind::Object, true, "pulp.timeline.modulator"},
                 {"modulator_id", SchemaValueKind::U64String},
                 {"replacement", SchemaValueKind::Object, true, "pulp.timeline.modulator"},
                 {"sequence_id", SchemaValueKind::U64String},
                 {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(
        builtin("pulp.timeline.command.insert_macro", SchemaDomain::Command,
                {{"macro", SchemaValueKind::Object, true, "pulp.timeline.macro_control"},
                 {"sequence_id", SchemaValueKind::U64String},
                 {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.remove_macro", SchemaDomain::Command,
                              {{"macro_id", SchemaValueKind::U64String},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(
        builtin("pulp.timeline.command.set_macro", SchemaDomain::Command,
                {{"expected", SchemaValueKind::Object, true, "pulp.timeline.macro_control"},
                 {"macro_id", SchemaValueKind::U64String},
                 {"replacement", SchemaValueKind::Object, true, "pulp.timeline.macro_control"},
                 {"sequence_id", SchemaValueKind::U64String},
                 {"track_id", SchemaValueKind::U64String}}));
    // The two floats are spelled as their IEEE-754 bit patterns, exactly as
    // macro_control.value_bits spells the field they gate. A decimal spelling
    // here would reintroduce a round-trip hazard in the one command whose whole
    // purpose is an exact float gate.
    schemas.push_back(builtin("pulp.timeline.command.set_macro_value", SchemaDomain::Command,
                              {{"expected_bits", SchemaValueKind::U32},
                               {"macro_id", SchemaValueKind::U64String},
                               {"replacement_bits", SchemaValueKind::U32},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    // A route carries the whole connection on the wire, referencing the
    // document schema that already spells one, so a command and a document
    // never disagree about what a route is -- including its bypass, which is a
    // value an edit states rather than a state an edit discards.
    schemas.push_back(
        builtin("pulp.timeline.command.insert_modulation_route", SchemaDomain::Command,
                {{"route", SchemaValueKind::Object, true, "pulp.timeline.modulation_route"},
                 {"sequence_id", SchemaValueKind::U64String},
                 {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.remove_modulation_route",
                              SchemaDomain::Command,
                              {{"route_id", SchemaValueKind::U64String},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(
        builtin("pulp.timeline.command.set_modulation_route", SchemaDomain::Command,
                {{"expected", SchemaValueKind::Object, true, "pulp.timeline.modulation_route"},
                 {"replacement", SchemaValueKind::Object, true, "pulp.timeline.modulation_route"},
                 {"route_id", SchemaValueKind::U64String},
                 {"sequence_id", SchemaValueKind::U64String},
                 {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.insert_scene", SchemaDomain::Command,
                              {{"before_scene_id", SchemaValueKind::U64String, false},
                               {"scene", SchemaValueKind::Object, true, "pulp.timeline.scene"},
                               {"sequence_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin(
        "pulp.timeline.command.remove_scene", SchemaDomain::Command,
        {{"scene_id", SchemaValueKind::U64String}, {"sequence_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.insert_slot", SchemaDomain::Command,
                              {{"before_slot_id", SchemaValueKind::U64String, false},
                               {"scene_id", SchemaValueKind::U64String},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"slot", SchemaValueKind::Object, true, "pulp.timeline.slot"}}));
    schemas.push_back(builtin("pulp.timeline.command.remove_slot", SchemaDomain::Command,
                              {{"scene_id", SchemaValueKind::U64String},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"slot_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.insert_track", SchemaDomain::Command,
                              {{"before_track_id", SchemaValueKind::U64String, false},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track", SchemaValueKind::Object, true, "pulp.timeline.track"}}));
    schemas.push_back(builtin(
        "pulp.timeline.command.remove_track", SchemaDomain::Command,
        {{"sequence_id", SchemaValueKind::U64String}, {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.set_track_name", SchemaDomain::Command,
                              {{"expected", SchemaValueKind::String},
                               {"replacement", SchemaValueKind::String},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.move_track", SchemaDomain::Command,
                              {{"expected_before_track_id", SchemaValueKind::U64String, false},
                               {"replacement_before_track_id", SchemaValueKind::U64String, false},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin(
        "pulp.timeline.command.insert_device", SchemaDomain::Command,
        {{"before_device_id", SchemaValueKind::U64String, false},
         {"placement", SchemaValueKind::Object, true, "pulp.timeline.device_placement"},
         {"sequence_id", SchemaValueKind::U64String},
         {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.remove_device", SchemaDomain::Command,
                              {{"device_id", SchemaValueKind::U64String},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin(
        "pulp.timeline.command.move_device", SchemaDomain::Command,
        {{"device_id", SchemaValueKind::U64String},
         {"expected_before_device_id", SchemaValueKind::U64String, false},
         {"replacement_before_device_id", SchemaValueKind::U64String, false},
         {"sequence_id", SchemaValueKind::U64String},
         {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.retarget_device", SchemaDomain::Command,
                              {{"device_id", SchemaValueKind::U64String},
                               {"expected", SchemaValueKind::Object},
                               {"replacement", SchemaValueKind::Object},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.set_device_state", SchemaDomain::Command,
                              {{"device_id", SchemaValueKind::U64String},
                               {"expected", SchemaValueKind::String, false},
                               {"replacement", SchemaValueKind::String, false},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.set_track_mixer", SchemaDomain::Command,
                              {{"expected", SchemaValueKind::Object, true,
                                "pulp.timeline.track_mixer"},
                               {"replacement", SchemaValueKind::Object, true,
                                "pulp.timeline.track_mixer"},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.set_track_freeze", SchemaDomain::Command,
                              {{"expected", SchemaValueKind::Object, false},
                               {"replacement", SchemaValueKind::Object, false},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    schemas.push_back(
        builtin("pulp.timeline.command.insert_sequence", SchemaDomain::Command,
                {{"sequence", SchemaValueKind::Object, true, "pulp.timeline.sequence"}}));
    schemas.push_back(builtin("pulp.timeline.command.clone_sequence", SchemaDomain::Command,
                              {{"cloned_sequence_id", SchemaValueKind::U64String},
                               {"id_remap", SchemaValueKind::Array},
                               {"source_sequence_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.remove_sequence", SchemaDomain::Command,
                              {{"sequence_id", SchemaValueKind::U64String}}));
    schemas.push_back(builtin("pulp.timeline.command.set_clip_sequence_ref", SchemaDomain::Command,
                              {{"clip_id", SchemaValueKind::U64String},
                               {"expected", SchemaValueKind::Object},
                               {"replacement", SchemaValueKind::Object},
                               {"sequence_id", SchemaValueKind::U64String},
                               {"track_id", SchemaValueKind::U64String}}));
    for (auto& schema : schemas) {
        auto result = builder.register_type(std::move(schema));
        if (!result)
            return result;
    }
    return runtime::Result<SchemaRegistration, SchemaError>(runtime::Ok(SchemaRegistration{}));
}

runtime::Result<SchemaRegistry, SchemaError> make_builtin_timeline_registry() {
    SchemaRegistryBuilder builder;
    auto registered = register_builtin_timeline_schemas(builder);
    if (!registered)
        return schema_fail<SchemaRegistry>(registered.error().code, registered.error().type_name,
                                           registered.error().version);
    return std::move(builder).build();
}

} // namespace pulp::timeline
