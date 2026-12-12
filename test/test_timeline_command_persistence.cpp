#include "support/timeline_persistence_test_support.hpp"

#include <pulp/timeline/document_session.hpp>

#include <array>
#include <span>
#include <string_view>

namespace {

Project command_payload_project() {
    auto clip = take(Clip::create({7}, {0}, {100}, EmptyContent{}));
    auto curve = take(AutomationCurve::create({{{10}, {0}, 0.25f}, {{11}, {50}, 0.75f}}));
    auto automation =
        take(AutomationLane::create({9}, DeviceParameterTarget{{8}, 42}, std::move(curve)));
    auto recording =
        take(Take::create({13}, MediaRef{{20}, {0}, 100}, {0}, RationalRate{48'000, 1}));
    auto take_lane = take(TakeLane::create({12}, "recording", {recording},
                                           {{.take_id = {13}, .range = {{0}, 50, {48'000, 1}}}}));
    TrackFreeze freeze{
        MediaRef{{20}, {0}, 100},
        {0},
        {48'000, 1},
        hash('f'),
    };
    auto track = take(Track::create(TrackInput{
        .id = {6},
        .name = "authored",
        .clips = {clip},
        .device_chain = {{{8}}},
        .automation_lanes = {automation},
        .modulators = {Modulator{{16}, ModulatorKind::Lfo, "wobble"}},
        .macros = {MacroControl{{17}, "brightness", 0.5f}},
        .modulation_routes = {ModulationRoute{{18},
                                              {{16}, ModulationSourceKind::Modulator},
                                              TrackMixerTarget{TrackMixerParameter::Gain},
                                              0.5f,
                                              true}},
        .take_lanes = {take_lane},
        .record_armed = true,
        .active_take_lane_id = {12},
        .freeze = freeze,
    }));
    auto sequence = take(Sequence::create({5}, "root", TickDuration{100}, std::nullopt, {track},
                                          {SequenceMarker{{14}, "verse", {0}}},
                                          {SequenceRegion{{15}, "chorus", {0}, {50}}}));
    MediaAsset asset{{20}, "take.wav", 1'000, {48'000, 1}, hash('d'), AssetStoragePolicy::External,
                     {},   {},         {}};
    return take(
        Project::create(ProjectInput{{1}, "command payloads", 21, {5}, {asset}, {sequence}}));
}

const JsonValue& member(const JsonValue& value, std::string_view name) {
    const auto* found = value.find(name);
    REQUIRE(found != nullptr);
    return *found;
}

std::string envelope(std::string_view type, std::string data, int version = 1) {
    return "{\"data\":" + std::move(data) + ",\"type_name\":\"" + std::string(type) +
           "\",\"version\":" + std::to_string(version) + "}";
}

} // namespace

TEST_CASE("Track mixer command v2 preserves flags and refuses older readers") {
    const auto registry = builtins();
    const auto* schema =
        registry.find(SchemaDomain::Command, "pulp.timeline.command.set_track_mixer");
    REQUIRE(schema != nullptr);
    REQUIRE(schema->current_version == 2);
    const auto current = envelope(
        "pulp.timeline.command.set_track_mixer",
        R"({"expected":{"gain_linear_bits":"1065353216","pan_bits":"0"},)"
        R"("replacement":{"gain_linear_bits":"1056964608","muted":true,"pan_bits":"0","phase_inverted":true,"solo_safe":true,"soloed":true},)"
        R"("sequence_id":"5","track_id":"6"})",
        2);
    const auto decoded = take(deserialize_commands("[" + current + "]", registry));
    REQUIRE(decoded.size() == 1);
    const auto& mixer = std::get<SetTrackMixer>(decoded[0]);
    REQUIRE(mixer.expected == TrackMixer{});
    REQUIRE(mixer.replacement == TrackMixer{0.5f, 0.0f, true, true, true, true});

    SchemaRegistryBuilder legacy_builder;
    for (const auto& entry : registry.types()) {
        auto legacy = entry;
        if (legacy.domain == SchemaDomain::Command && legacy.type_name == schema->type_name)
            legacy.current_version = 1;
        REQUIRE(legacy_builder.register_type(std::move(legacy)));
    }
    const auto legacy_registry = take(std::move(legacy_builder).build());
    const auto legacy = envelope(
        schema->type_name, R"({"expected":{"gain_linear_bits":"1065353216","pan_bits":"0"},)"
                           R"("replacement":{"gain_linear_bits":"1056964608","pan_bits":"0"},)"
                           R"("sequence_id":"5","track_id":"6"})");
    REQUIRE(deserialize_commands("[" + legacy + "]", legacy_registry));
    const auto old_reader = deserialize_commands("[" + current + "]", legacy_registry);
    REQUIRE_FALSE(old_reader);
    REQUIRE(old_reader.error().code == PersistenceErrorCode::UnsupportedSchemaVersion);
    REQUIRE(old_reader.error().path == "/0");

    const auto downgrade =
        registry.migrate(SchemaDomain::Command, schema->type_name, 2, 1, current);
    REQUIRE_FALSE(downgrade);
    REQUIRE(downgrade.error().code == PersistenceErrorCode::MigrationPathMissing);
}

TEST_CASE("Track mixer legacy v1 keeps gain pan semantics and rejects flags") {
    const auto registry = builtins();
    const std::string expected = R"({"gain_linear_bits":"1065353216","pan_bits":"0"})";
    const std::string replacement = R"({"gain_linear_bits":"1056964608","pan_bits":"1048576000"})";
    const auto command = [&](const std::string& before, const std::string& after) {
        return "[" +
               envelope("pulp.timeline.command.set_track_mixer",
                        "{\"expected\":" + before + ",\"replacement\":" + after +
                            R"(,"sequence_id":"5","track_id":"6"})") +
               "]";
    };
    const auto decoded = take(deserialize_commands(command(expected, replacement), registry));
    REQUIRE(decoded.size() == 1);
    REQUIRE(std::get<SetTrackMixer>(decoded[0]).expected == TrackMixer{});
    REQUIRE(std::get<SetTrackMixer>(decoded[0]).replacement == TrackMixer{0.5f, 0.25f});

    for (const auto flag : {"muted", "soloed", "solo_safe", "phase_inverted"}) {
        for (const auto value : {"false", "true"}) {
            const auto flagged =
                expected.substr(0, expected.size() - 1) + ",\"" + flag + "\":" + value + "}";
            for (const bool flag_expected : {false, true}) {
                INFO(flag);
                INFO(value);
                INFO(flag_expected);
                const auto rejected =
                    deserialize_commands(command(flag_expected ? flagged : expected,
                                                 flag_expected ? replacement : flagged),
                                         registry);
                REQUIRE_FALSE(rejected);
                REQUIRE(rejected.error().code == PersistenceErrorCode::InvalidSchema);
            }
        }
    }
}

TEST_CASE("Typed command JSON decodes every registered mutation variant") {
    const auto registry = builtins();
    const auto snapshot = take(serialize_project(command_payload_project(), registry)).json;
    const auto parsed = take(parse_json(snapshot));
    const auto& project_data = member(parsed->root(), "data");
    const auto& asset = member(project_data, "assets").array[0];
    const auto& sequence = member(project_data, "sequences").array[0];
    const auto& track = member(member(sequence, "data"), "tracks").array[0];
    const auto& track_data = member(track, "data");
    const auto& device = member(track_data, "device_chain").array[0];
    const auto& clip = member(track_data, "clips").array[0];
    const auto& automation = member(track_data, "automation_lanes").array[0];
    const auto& take_lane = member(track_data, "take_lanes").array[0];
    const auto& take_value = member(member(take_lane, "data"), "takes").array[0];
    const auto& freeze = member(track_data, "freeze");
    const auto& modulator = member(track_data, "modulators").array[0];
    const auto& macro = member(track_data, "macros").array[0];
    const auto& route = member(track_data, "modulation_routes").array[0];
    const auto& marker = member(member(sequence, "data"), "markers").array[0];
    const auto& region = member(member(sequence, "data"), "regions").array[0];
    const auto& groove = member(member(sequence, "data"), "groove");
    const auto& tempo_map = member(project_data, "tempo_map");
    const auto& meter_map = member(project_data, "meter_map");

    const std::string musical_range =
        R"({"duration_ticks":"100","kind":"musical","start_ticks":"0"})";
    const std::string moved_range =
        R"({"duration_ticks":"100","kind":"musical","start_ticks":"100"})";
    const std::string playback =
        R"({"fade_in_duration":"0","fade_out_duration":"0","gain_linear_bits":"1065353216"})";
    const std::string quieter =
        R"({"fade_in_duration":"0","fade_out_duration":"0","gain_linear_bits":"1056964608"})";
    const std::string comp =
        R"([{"sample_count":"50","sample_rate":{"denominator":"1","numerator":"48000"},"start":"0","take_id":"13"}])";
    const std::string note =
        R"({"channel":0,"duration_ticks":"25","id":"10","pitch":60,"start_ticks":"0","velocity":32768})";
    const std::string transformed_note =
        R"({"channel":0,"duration_ticks":"25","id":"10","pitch":72,"start_ticks":"0","velocity":32768})";

    std::vector<std::string> encoded{
        envelope("pulp.timeline.command.insert_clip",
                 "{\"clip\":" + std::string(parsed->raw(clip)) +
                     R"(,"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.remove_clip",
                 R"({"clip_id":"7","sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.insert_automation_lane",
                 "{\"lane\":" + std::string(parsed->raw(automation)) +
                     R"(,"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.remove_automation_lane",
                 R"({"lane_id":"9","sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.move_clip", R"({"clip_id":"7","expected_range":)" +
                                                        musical_range + R"(,"replacement_range":)" +
                                                        moved_range +
                                                        R"(,"sequence_id":"5","track_id":"6"})"),
        envelope(
            "pulp.timeline.command.set_note_velocity",
            R"({"clip_id":"7","expected_velocity":32768,"note_id":"10","replacement_velocity":49152,"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.replace_note_content",
                 R"({"clip_id":"7","expected":[)" + note + R"(],"replacement":[)" +
                     transformed_note + R"(],"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.set_clip_playback_properties",
                 R"({"clip_id":"7","expected":)" + playback + R"(,"replacement":)" + quieter +
                     R"(,"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.set_tempo_map",
                 "{\"expected\":" + std::string(parsed->raw(tempo_map)) +
                     ",\"replacement\":" + std::string(parsed->raw(tempo_map)) + "}"),
        envelope("pulp.timeline.command.set_meter_map",
                 "{\"expected\":" + std::string(parsed->raw(meter_map)) +
                     ",\"replacement\":" + std::string(parsed->raw(meter_map)) + "}"),
        envelope("pulp.timeline.command.create_asset",
                 "{\"asset\":" + std::string(parsed->raw(asset)) + "}"),
        envelope("pulp.timeline.command.remove_asset", R"({"asset_id":"20"})"),
        envelope("pulp.timeline.command.insert_take_lane",
                 "{\"lane\":" + std::string(parsed->raw(take_lane)) +
                     R"(,"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.remove_take_lane",
                 R"({"lane_id":"12","sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.insert_take",
                 R"({"lane_id":"12","sequence_id":"5","take":)" +
                     std::string(parsed->raw(take_value)) + R"(,"track_id":"6"})"),
        envelope("pulp.timeline.command.remove_take",
                 R"({"lane_id":"12","sequence_id":"5","take_id":"13","track_id":"6"})"),
        envelope("pulp.timeline.command.set_record_arm",
                 R"({"expected":true,"replacement":false,"sequence_id":"5","track_id":"6"})"),
        envelope(
            "pulp.timeline.command.set_active_take_lane",
            R"({"expected_lane_id":"12","replacement_lane_id":"0","sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.set_take_comp",
                 R"({"expected":)" + comp +
                     R"(,"lane_id":"12","replacement":[],"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.set_track_freeze",
                 "{\"expected\":" + std::string(parsed->raw(freeze)) +
                     R"(,"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.insert_marker",
                 "{\"marker\":" + std::string(parsed->raw(marker)) + R"(,"sequence_id":"5"})"),
        envelope("pulp.timeline.command.remove_marker", R"({"marker_id":"14","sequence_id":"5"})"),
        envelope("pulp.timeline.command.insert_region",
                 "{\"region\":" + std::string(parsed->raw(region)) + R"(,"sequence_id":"5"})"),
        envelope("pulp.timeline.command.remove_region", R"({"region_id":"15","sequence_id":"5"})"),
        envelope(
            "pulp.timeline.command.set_chord_scale_lane",
            R"({"expected":[],"replacement":[{"chord_quality":"minor7","chord_root":9,"position":"0","scale_mode":"dorian","scale_root":9}],"sequence_id":"5"})"),
        envelope("pulp.timeline.command.set_groove",
                 "{\"expected\":" + std::string(parsed->raw(groove)) + ",\"replacement\":" +
                     std::string(parsed->raw(groove)) + R"(,"sequence_id":"5"})"),
        envelope(
            "pulp.timeline.command.insert_scene",
            R"({"before_scene_id":"32","scene":{"data":{"id":"30","name":"launch","slots":[]},"type_name":"pulp.timeline.scene","version":1},"sequence_id":"5"})"),
        envelope("pulp.timeline.command.remove_scene", R"({"scene_id":"30","sequence_id":"5"})"),
        envelope(
            "pulp.timeline.command.insert_slot",
            R"({"before_slot_id":"33","scene_id":"30","sequence_id":"5","slot":{"data":{"clip_id":"7","follow":{"choices":[],"grid":"0","repetitions":1},"id":"31","launch_quantize":{"grid":"0","phase":"0"}},"type_name":"pulp.timeline.slot","version":1}})"),
        envelope("pulp.timeline.command.remove_slot",
                 R"({"scene_id":"30","sequence_id":"5","slot_id":"31"})"),
        envelope("pulp.timeline.command.insert_sequence",
                 "{\"sequence\":" + std::string(parsed->raw(sequence)) + "}"),
        envelope(
            "pulp.timeline.command.clone_sequence",
            R"({"cloned_sequence_id":"30","id_remap":[{"new_id":"30","old_id":"5"},{"new_id":"31","old_id":"6"},{"new_id":"32","old_id":"7"},{"new_id":"33","old_id":"8"},{"new_id":"34","old_id":"9"},{"new_id":"35","old_id":"10"},{"new_id":"36","old_id":"11"},{"new_id":"37","old_id":"12"},{"new_id":"38","old_id":"13"},{"new_id":"39","old_id":"14"},{"new_id":"40","old_id":"15"}],"source_sequence_id":"5"})"),
        envelope("pulp.timeline.command.remove_sequence", R"({"sequence_id":"30"})"),
        envelope(
            "pulp.timeline.command.set_clip_sequence_ref",
            R"({"clip_id":"7","expected":{"sequence_id":"30","source_start":"0"},"replacement":{"sequence_id":"30","source_start":"100"},"sequence_id":"5","track_id":"6"})"),
        envelope(
            "pulp.timeline.command.set_track_mixer",
            R"({"expected":{"gain_linear_bits":"1065353216","pan_bits":"0"},)"
            R"("replacement":{"gain_linear_bits":"1056964608","muted":true,"pan_bits":"0","phase_inverted":true,"solo_safe":true,"soloed":true},)"
            R"("sequence_id":"5","track_id":"6"})",
            2),
        envelope("pulp.timeline.command.insert_track",
                 R"({"before_track_id":"34","sequence_id":"5","track":)" +
                     std::string(parsed->raw(track)) + "}"),
        envelope("pulp.timeline.command.remove_track", R"({"sequence_id":"5","track_id":"6"})"),
        envelope(
            "pulp.timeline.command.set_track_name",
            R"({"expected":"authored","replacement":"lead vocal","sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.move_track",
                 R"({"expected_before_track_id":"34","replacement_before_track_id":"35",)"
                 R"("sequence_id":"5","track_id":"6"})"),
        // Appended, like every entry before it: the assertions below are keyed
        // by index into this list, so a new envelope anywhere but the end
        // renumbers all of them.
        envelope("pulp.timeline.command.set_note_events",
                 R"({"clip_id":"7","expected":[)" + note + R"(],"replacement":[)" +
                     transformed_note + R"(],"sequence_id":"5","track_id":"6"})"),
        envelope(
            "pulp.timeline.command.insert_notes",
            R"({"clip_id":"7","modifiers":[{"condition":"fill","condition_offset":1,"condition_period":4,"note_id":"10","probability":16384,"ratchet_count":2}],"notes":[)" +
                note + R"(],"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.remove_notes",
                 R"({"clip_id":"7","expected":[)" + transformed_note +
                     R"(],"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.insert_device",
                 R"({"before_device_id":"8","placement":)" + std::string(parsed->raw(device)) +
                     R"(,"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.remove_device",
                 R"({"device_id":"8","sequence_id":"5","track_id":"6"})"),
        envelope(
            "pulp.timeline.command.move_device",
            R"({"device_id":"8","expected_before_device_id":"9","replacement_before_device_id":"10","sequence_id":"5","track_id":"6"})"),
        envelope(
            "pulp.timeline.command.retarget_device",
            R"({"device_id":"8","expected":{"binding_key":"","bypassed":false,"device_kind":"unresolved","position":"pre_fader","slot_kind":"audio_to_audio","wet_dry_bits":1065353216},"replacement":{"binding_key":"pulp.effect.delay","bypassed":true,"device_kind":"built_in","position":"post_fader","slot_kind":"audio_to_audio","wet_dry_bits":1056964608},"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.set_device_state",
                 R"({"device_id":"8","expected":")" + std::string(64, 'd') +
                     R"(","replacement":")" + std::string(64, 'e') +
                     R"(","sequence_id":"5","track_id":"6"})"),
        // Intensity travels as its float bit pattern: 1056964608 is 0.5f and
        // 1065353216 is 1.0f. A decimal literal would round-trip through the
        // parser and could land one ulp away, which an exact-value gate reads
        // as a different lane.
        envelope("pulp.timeline.command.set_dynamics_lane",
                 R"({"expected":[],"replacement":[{"intensity_bits":"1056964608",)"
                 R"("interpolation":"continuous","position":"0"},)"
                 R"({"intensity_bits":"1065353216","interpolation":"hold","position":"1920"}],)"
                 R"("sequence_id":"5"})"),
        // The lane address travels as its five raw wire components rather than
        // a controller-family name, so a controller nobody anticipated needs
        // new values and not a new type.
        envelope("pulp.timeline.command.insert_midi_expression_lane",
                 R"({"clip_id":"7","lane":{"bank":0,"channel":2,"group":0,"id":"11",)"
                 R"("index":74,"points":[{"id":"12","position_ticks":"0","value":0},)"
                 R"({"id":"13","position_ticks":"960","value":4294967295}],"status":11},)"
                 R"("sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.remove_midi_expression_lane",
                 R"({"clip_id":"7","lane_id":"11","sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.set_midi_expression_lane_points",
                 R"({"clip_id":"7","expected":[{"id":"12","position_ticks":"0","value":0}],)"
                 R"("lane_id":"11","replacement":[{"id":"12","position_ticks":"0",)"
                 R"("value":8192}],"sequence_id":"5","track_id":"6"})"),
        // Both sides carry the whole region envelope and differ only in role,
        // which is the member a generator dispatches on and the one a
        // member-by-member comparison is most likely to forget.
        envelope("pulp.timeline.command.set_region",
                 R"({"expected":{"data":{"duration":"960","id":"15","name":"section",)"
                 R"("position":"0","role":"verse"},"type_name":"pulp.timeline.region",)"
                 R"("version":1},"replacement":{"data":{"duration":"960","id":"15",)"
                 R"("name":"section","position":"0","role":"chorus"},)"
                 R"("type_name":"pulp.timeline.region","version":1},"sequence_id":"5"})"),
        // An omitted side is the claim "no tuning", not a missing member, so
        // this payload states clearing a project from equal temperament to
        // nothing at all.
        envelope("pulp.timeline.command.set_project_tuning",
                 R"({"expected":{"keyboard_map_content":null,)"
                 R"("reference_pitch_millihertz":432000,"scale_content":null,)"
                 R"("system":"equal_temperament"}})"),
        envelope("pulp.timeline.command.set_track_tuning",
                 R"({"expected":null,"replacement":{"keyboard_map_content":null,)"
                 R"("reference_pitch_millihertz":415000,"scale_content":null,)"
                 R"("system":"mts_esp"},"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.insert_modulator",
                 "{\"modulator\":" + std::string(parsed->raw(modulator)) +
                     R"(,"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.remove_modulator",
                 R"({"modulator_id":"16","sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.set_modulator",
                 "{\"expected\":" + std::string(parsed->raw(modulator)) +
                     R"(,"modulator_id":"16","replacement":)" +
                     std::string(parsed->raw(modulator)) + R"(,"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.insert_macro",
                 "{\"macro\":" + std::string(parsed->raw(macro)) +
                     R"(,"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.remove_macro",
                 R"({"macro_id":"17","sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.set_macro",
                 "{\"expected\":" + std::string(parsed->raw(macro)) +
                     R"(,"macro_id":"17","replacement":)" + std::string(parsed->raw(macro)) +
                     R"(,"sequence_id":"5","track_id":"6"})"),
        // Both floats are the IEEE-754 bit patterns of 0.5 and 0.25, the same
        // spelling the macro document schema uses for the field they gate.
        envelope("pulp.timeline.command.set_macro_value",
                 R"({"expected_bits":"1056964608","macro_id":"17",)"
                 R"("replacement_bits":"1048576000","sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.insert_modulation_route",
                 "{\"route\":" + std::string(parsed->raw(route)) +
                     R"(,"sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.remove_modulation_route",
                 R"({"route_id":"18","sequence_id":"5","track_id":"6"})"),
        envelope("pulp.timeline.command.set_modulation_route",
                 "{\"expected\":" + std::string(parsed->raw(route)) + R"(,"replacement":)" +
                     std::string(parsed->raw(route)) +
                     R"(,"route_id":"18","sequence_id":"5","track_id":"6"})"),
    };
    std::string batch = "[";
    for (std::size_t index = 0; index < encoded.size(); ++index) {
        if (index != 0)
            batch += ",";
        batch += encoded[index];
    }
    batch += "]";

    const auto commands = take(deserialize_commands(batch, registry));
    REQUIRE(commands.size() == std::variant_size_v<Command>);
    REQUIRE(std::holds_alternative<InsertClip>(commands[0]));
    REQUIRE(std::holds_alternative<RemoveClip>(commands[1]));
    REQUIRE(std::holds_alternative<InsertAutomationLane>(commands[2]));
    REQUIRE(std::holds_alternative<RemoveAutomationLane>(commands[3]));
    REQUIRE(std::holds_alternative<MoveClip>(commands[4]));
    REQUIRE(std::holds_alternative<SetNoteVelocity>(commands[5]));
    REQUIRE(std::holds_alternative<ReplaceNoteContent>(commands[6]));
    REQUIRE(std::holds_alternative<SetClipPlaybackProperties>(commands[7]));
    REQUIRE(std::holds_alternative<SetTempoMap>(commands[8]));
    REQUIRE(std::holds_alternative<SetMeterMap>(commands[9]));
    REQUIRE(std::holds_alternative<CreateAsset>(commands[10]));
    REQUIRE(std::holds_alternative<RemoveAsset>(commands[11]));
    REQUIRE(std::holds_alternative<InsertTakeLane>(commands[12]));
    REQUIRE(std::holds_alternative<RemoveTakeLane>(commands[13]));
    REQUIRE(std::holds_alternative<InsertTake>(commands[14]));
    REQUIRE(std::holds_alternative<RemoveTake>(commands[15]));
    REQUIRE(std::holds_alternative<SetRecordArm>(commands[16]));
    REQUIRE(std::holds_alternative<SetActiveTakeLane>(commands[17]));
    REQUIRE(std::holds_alternative<SetTakeComp>(commands[18]));
    REQUIRE(std::holds_alternative<SetTrackFreeze>(commands[19]));
    REQUIRE(std::holds_alternative<InsertMarker>(commands[20]));
    REQUIRE(std::holds_alternative<RemoveMarker>(commands[21]));
    REQUIRE(std::holds_alternative<InsertRegion>(commands[22]));
    REQUIRE(std::holds_alternative<RemoveRegion>(commands[23]));
    REQUIRE(std::holds_alternative<SetChordScaleLane>(commands[24]));
    REQUIRE(std::holds_alternative<SetGroove>(commands[25]));
    REQUIRE(std::holds_alternative<InsertScene>(commands[26]));
    REQUIRE(std::get<InsertScene>(commands[26]).before_scene_id == ItemId{32});
    REQUIRE(std::holds_alternative<RemoveScene>(commands[27]));
    REQUIRE(std::holds_alternative<InsertSlot>(commands[28]));
    REQUIRE(std::get<InsertSlot>(commands[28]).before_slot_id == ItemId{33});
    REQUIRE(std::holds_alternative<RemoveSlot>(commands[29]));
    REQUIRE(std::holds_alternative<InsertSequence>(commands[30]));
    REQUIRE(std::holds_alternative<CloneSequence>(commands[31]));
    REQUIRE(std::holds_alternative<RemoveSequence>(commands[32]));
    REQUIRE(std::holds_alternative<SetClipSequenceRef>(commands[33]));
    REQUIRE(std::holds_alternative<SetTrackMixer>(commands[34]));
    REQUIRE(std::get<SetTrackMixer>(commands[34]).replacement ==
            TrackMixer{0.5f, 0.0f, true, true, true, true});
    REQUIRE(std::holds_alternative<InsertTrack>(commands[35]));
    REQUIRE(std::get<InsertTrack>(commands[35]).before_track_id == ItemId{34});
    REQUIRE(std::get<InsertTrack>(commands[35]).track.id() == ItemId{6});
    REQUIRE(std::holds_alternative<RemoveTrack>(commands[36]));
    REQUIRE(std::holds_alternative<SetTrackName>(commands[37]));
    REQUIRE(std::get<SetTrackName>(commands[37]).expected == "authored");
    REQUIRE(std::get<SetTrackName>(commands[37]).replacement == "lead vocal");
    REQUIRE(std::holds_alternative<MoveTrack>(commands[38]));
    REQUIRE(std::get<MoveTrack>(commands[38]).expected_before_track_id == ItemId{34});
    REQUIRE(std::get<MoveTrack>(commands[38]).replacement_before_track_id == ItemId{35});
    REQUIRE(std::holds_alternative<SetNoteEvents>(commands[39]));
    // Both arrays decode to the note they name, and the pitch is what the two
    // fixtures differ in — asserting the sizes alone would pass on a decoder
    // that read the same array twice.
    const auto& note_events = std::get<SetNoteEvents>(commands[39]);
    REQUIRE(note_events.clip_id == ItemId{7});
    REQUIRE(note_events.expected.size() == 1);
    REQUIRE(note_events.replacement.size() == 1);
    REQUIRE(note_events.expected[0].id == ItemId{10});
    REQUIRE(note_events.expected[0].pitch == 60);
    REQUIRE(note_events.replacement[0].id == ItemId{10});
    REQUIRE(note_events.replacement[0].pitch == 72);
    REQUIRE(std::holds_alternative<InsertNotes>(commands[40]));
    const auto& insert_notes = std::get<InsertNotes>(commands[40]);
    REQUIRE(insert_notes.notes.size() == 1);
    REQUIRE(insert_notes.notes[0].id == ItemId{10});
    REQUIRE(insert_notes.modifiers.size() == 1);
    REQUIRE(insert_notes.modifiers[0].condition == NoteConditionKind::Fill);
    REQUIRE(std::holds_alternative<RemoveNotes>(commands[41]));
    const auto& remove_notes = std::get<RemoveNotes>(commands[41]);
    REQUIRE(remove_notes.expected.size() == 1);
    REQUIRE(remove_notes.expected[0].pitch == 72);
    REQUIRE(std::holds_alternative<InsertDevice>(commands[42]));
    const auto& insert_device = std::get<InsertDevice>(commands[42]);
    REQUIRE(insert_device.placement.id == ItemId{8});
    REQUIRE(insert_device.before_device_id == ItemId{8});
    REQUIRE(std::holds_alternative<RemoveDevice>(commands[43]));
    REQUIRE(std::get<RemoveDevice>(commands[43]).device_id == ItemId{8});
    REQUIRE(std::holds_alternative<MoveDevice>(commands[44]));
    REQUIRE(std::get<MoveDevice>(commands[44]).replacement_before_device_id == ItemId{10});
    REQUIRE(std::holds_alternative<RetargetDevice>(commands[45]));
    REQUIRE(std::get<RetargetDevice>(commands[45]).replacement.binding_key ==
            "pulp.effect.delay");
    REQUIRE(std::holds_alternative<SetDeviceState>(commands[46]));
    REQUIRE(std::get<SetDeviceState>(commands[46]).replacement == hash('e'));
    REQUIRE(std::holds_alternative<SetDynamicsLane>(commands[47]));
    const auto& dynamics = std::get<SetDynamicsLane>(commands[47]);
    REQUIRE(dynamics.expected.empty());
    REQUIRE(dynamics.replacement.events().size() == 2);
    REQUIRE(dynamics.replacement.events()[0].intensity == 0.5f);
    REQUIRE(dynamics.replacement.events()[1].intensity == 1.0f);
    REQUIRE(dynamics.replacement.events()[1].interpolation == AutomationInterpolation::Hold);
    REQUIRE(std::holds_alternative<InsertMidiExpressionLane>(commands[48]));
    const auto& inserted_lane = std::get<InsertMidiExpressionLane>(commands[48]).lane;
    REQUIRE(inserted_lane.id == ItemId{11});
    REQUIRE(inserted_lane.address == MidiLaneAddress{0, 2, 11, 0, 74});
    REQUIRE(inserted_lane.points.size() == 2);
    REQUIRE(inserted_lane.points[1].value == 0xffffffffu);
    // The flag is a derivation receipt, so a decoded payload never carries one
    // set even when the document it targets has chased points of its own.
    REQUIRE_FALSE(inserted_lane.points[0].chased);
    REQUIRE(std::holds_alternative<RemoveMidiExpressionLane>(commands[49]));
    REQUIRE(std::get<RemoveMidiExpressionLane>(commands[49]).lane_id == ItemId{11});
    REQUIRE(std::holds_alternative<SetMidiExpressionLanePoints>(commands[50]));
    const auto& lane_points = std::get<SetMidiExpressionLanePoints>(commands[50]);
    REQUIRE(lane_points.lane_id == ItemId{11});
    REQUIRE(lane_points.expected.size() == 1);
    REQUIRE(lane_points.replacement.size() == 1);
    REQUIRE(lane_points.replacement[0].value == 8192u);
    REQUIRE(std::holds_alternative<SetRegion>(commands[51]));
    const auto& region_edit = std::get<SetRegion>(commands[51]);
    REQUIRE(region_edit.expected.id == region_edit.replacement.id);
    REQUIRE(region_edit.expected.role == SectionRole::Verse);
    REQUIRE(region_edit.replacement.role == SectionRole::Chorus);
    REQUIRE(std::holds_alternative<SetProjectTuning>(commands[52]));
    const auto& project_tuning = std::get<SetProjectTuning>(commands[52]);
    REQUIRE(project_tuning.expected.has_value());
    REQUIRE(project_tuning.expected->reference_pitch_millihertz == 432'000u);
    // The omitted member decodes as the claim that the project states no
    // tuning, which is why clearing is expressible at all.
    REQUIRE_FALSE(project_tuning.replacement.has_value());
    REQUIRE(std::holds_alternative<SetTrackTuning>(commands[53]));
    const auto& track_tuning = std::get<SetTrackTuning>(commands[53]);
    REQUIRE_FALSE(track_tuning.expected.has_value());
    REQUIRE(track_tuning.replacement.has_value());
    REQUIRE(track_tuning.replacement->system == TuningSystem::MtsEsp);
    REQUIRE(std::holds_alternative<InsertModulator>(commands[54]));
    REQUIRE(std::get<InsertModulator>(commands[54]).modulator.id == ItemId{16});
    REQUIRE(std::get<InsertModulator>(commands[54]).modulator.kind == ModulatorKind::Lfo);
    REQUIRE(std::get<InsertModulator>(commands[54]).modulator.name == "wobble");
    REQUIRE(std::holds_alternative<RemoveModulator>(commands[55]));
    REQUIRE(std::get<RemoveModulator>(commands[55]).modulator_id == ItemId{16});
    REQUIRE(std::holds_alternative<SetModulator>(commands[56]));
    const auto& modulator_edit = std::get<SetModulator>(commands[56]);
    REQUIRE(modulator_edit.modulator_id == ItemId{16});
    REQUIRE(modulator_edit.expected.id == modulator_edit.replacement.id);
    REQUIRE(std::holds_alternative<InsertMacro>(commands[57]));
    REQUIRE(std::get<InsertMacro>(commands[57]).macro.id == ItemId{17});
    // The authored position survives the wire bit-exactly, which is what makes
    // an exact-value gate over a float safe in this vocabulary.
    REQUIRE(std::get<InsertMacro>(commands[57]).macro.value == 0.5f);
    REQUIRE(std::holds_alternative<RemoveMacro>(commands[58]));
    REQUIRE(std::get<RemoveMacro>(commands[58]).macro_id == ItemId{17});
    REQUIRE(std::holds_alternative<SetMacro>(commands[59]));
    REQUIRE(std::get<SetMacro>(commands[59]).macro_id == ItemId{17});
    REQUIRE(std::holds_alternative<SetMacroValue>(commands[60]));
    const auto& macro_value = std::get<SetMacroValue>(commands[60]);
    REQUIRE(macro_value.macro_id == ItemId{17});
    REQUIRE(macro_value.expected == 0.5f);
    REQUIRE(macro_value.replacement == 0.25f);
    REQUIRE(std::holds_alternative<InsertModulationRoute>(commands[61]));
    const auto& inserted_route = std::get<InsertModulationRoute>(commands[61]).route;
    REQUIRE(inserted_route.id == ItemId{18});
    REQUIRE(inserted_route.source.id == ItemId{16});
    REQUIRE(inserted_route.source.kind == ModulationSourceKind::Modulator);
    // The depth survives the wire bit-exactly for the reason a macro position
    // does: both are persisted as IEEE-754 bit patterns.
    REQUIRE(inserted_route.depth == 0.5f);
    REQUIRE(inserted_route.enabled);
    REQUIRE(std::holds_alternative<RemoveModulationRoute>(commands[62]));
    REQUIRE(std::get<RemoveModulationRoute>(commands[62]).route_id == ItemId{18});
    REQUIRE(std::holds_alternative<SetModulationRoute>(commands[63]));
    const auto& route_edit = std::get<SetModulationRoute>(commands[63]);
    REQUIRE(route_edit.route_id == ItemId{18});
    REQUIRE(route_edit.expected.id == route_edit.replacement.id);

    DecodeLimits no_scenes;
    no_scenes.max_scenes = 0;
    auto scene_limited = deserialize_commands(batch, registry, no_scenes);
    REQUIRE_FALSE(scene_limited);
    REQUIRE(scene_limited.error().code == PersistenceErrorCode::LimitExceeded);

    DecodeLimits no_slots;
    no_slots.max_slots = 0;
    auto slot_limited = deserialize_commands(batch, registry, no_slots);
    REQUIRE_FALSE(slot_limited);
    REQUIRE(slot_limited.error().code == PersistenceErrorCode::LimitExceeded);
}

TEST_CASE("Batch note commands compare and charge every retained payload") {
    const NoteEvent note{{10}, {0}, {25}, 32768, 60, 0};
    NoteModifier modifier;
    modifier.note_id = note.id;
    modifier.probability = 16384;
    modifier.condition_period = 4;
    modifier.condition_offset = 1;
    modifier.ratchet_count = 2;
    modifier.condition = NoteConditionKind::Fill;

    const Command inserted = InsertNotes{{5}, {6}, {7}, {note}, {modifier}};
    CHECK(equivalent(inserted, Command(InsertNotes{{5}, {6}, {7}, {note}, {modifier}})));
    auto different_insert = std::get<InsertNotes>(inserted);
    different_insert.modifiers[0].probability += 1;
    CHECK_FALSE(equivalent(inserted, Command(std::move(different_insert))));
    CHECK(retained_size(inserted) ==
          sizeof(InsertNotes) + sizeof(NoteEvent) + sizeof(NoteModifier));

    const Command removed = RemoveNotes{{5}, {6}, {7}, {note}};
    CHECK(equivalent(removed, Command(RemoveNotes{{5}, {6}, {7}, {note}})));
    auto different_remove = std::get<RemoveNotes>(removed);
    different_remove.expected[0].pitch += 1;
    CHECK_FALSE(equivalent(removed, Command(std::move(different_remove))));
    CHECK(retained_size(removed) == sizeof(RemoveNotes) + sizeof(NoteEvent));

    std::vector<NoteEvent> many_notes(101, note);
    std::vector<NoteModifier> many_modifiers(101, modifier);
    const Command wide_insert =
        InsertNotes{{5}, {6}, {7}, std::move(many_notes), std::move(many_modifiers)};
    CHECK(retained_size(wide_insert) >=
          retained_size(inserted) + 100 * (sizeof(NoteEvent) + sizeof(NoteModifier)));

    std::vector<NoteEvent> many_expected(101, note);
    const Command wide_remove = RemoveNotes{{5}, {6}, {7}, std::move(many_expected)};
    CHECK(retained_size(wide_remove) >= retained_size(removed) + 100 * sizeof(NoteEvent));
}

TEST_CASE("Insert-notes persistence requires its complete inverse payload") {
    const auto registry = builtins();
    const auto missing_modifiers = deserialize_commands(
        "[" +
            envelope("pulp.timeline.command.insert_notes",
                     R"({"clip_id":"7","notes":[],"sequence_id":"5","track_id":"6"})") +
            "]",
        registry);
    REQUIRE_FALSE(missing_modifiers);

    const auto too_many_modifiers = deserialize_commands(
        "[" +
            envelope(
                "pulp.timeline.command.insert_notes",
                R"({"clip_id":"7","modifiers":[{"condition":"always","condition_offset":0,"condition_period":1,"note_id":"10","probability":65535,"ratchet_count":1}],"notes":[],"sequence_id":"5","track_id":"6"})") +
            "]",
        registry);
    REQUIRE_FALSE(too_many_modifiers);
    CHECK(too_many_modifiers.error().code == PersistenceErrorCode::LimitExceeded);
}

TEST_CASE("Typed command JSON rejects unknown types and invalid scalar widths") {
    const auto registry = builtins();
    auto empty = deserialize_commands("[]", registry);
    REQUIRE_FALSE(empty);
    REQUIRE(empty.error().code == PersistenceErrorCode::InvalidSchema);

    auto unknown = deserialize_commands(
        R"([{"data":{},"type_name":"pulp.timeline.command.unknown","version":1}])", registry);
    REQUIRE_FALSE(unknown);
    REQUIRE(unknown.error().code == PersistenceErrorCode::UnsupportedStructuralType);

    auto velocity = deserialize_commands(
        R"([{"data":{"clip_id":"3","expected_velocity":65536,"note_id":"4","replacement_velocity":1,"sequence_id":"1","track_id":"2"},"type_name":"pulp.timeline.command.set_note_velocity","version":1}])",
        registry);
    REQUIRE_FALSE(velocity);
    REQUIRE(velocity.error().code == PersistenceErrorCode::InvalidNumber);
}

TEST_CASE("Typed InsertScene command enforces the slot quota before decoding elements") {
    const auto registry = builtins();
    const std::string slot =
        R"({"data":{"clip_id":"7","follow":{"choices":[],"grid":"0","repetitions":1},"id":")";
    const auto command =
        R"([{"data":{"scene":{"data":{"id":"30","name":"launch","slots":[)" + slot + "31" +
        R"(","launch_quantize":{"grid":"0","phase":"0"}},"type_name":"pulp.timeline.slot","version":1},)" +
        slot + "32" +
        R"(","launch_quantize":{"grid":"0","phase":"0"}},"type_name":"pulp.timeline.slot","version":1},)" +
        slot + "33" +
        R"(","launch_quantize":{"grid":"0","phase":"0"}},"type_name":"pulp.timeline.slot","version":1}]},"type_name":"pulp.timeline.scene","version":1},"sequence_id":"5"},"type_name":"pulp.timeline.command.insert_scene","version":1}])";
    DecodeLimits limits;
    limits.max_slots = 2;

    auto rejected = deserialize_commands(command, registry, limits);

    REQUIRE_FALSE(rejected);
    REQUIRE(rejected.error().code == PersistenceErrorCode::LimitExceeded);
    REQUIRE(rejected.error().path == "/0/data/scene/data/slots");
    REQUIRE(rejected.error().actual == 3);
    REQUIRE(rejected.error().limit == 2);
}

TEST_CASE("Typed scene commands preserve exact nested field diagnostics") {
    const auto registry = builtins();
    auto invalid_follow = deserialize_commands(
        R"([{"data":{"scene_id":"30","sequence_id":"5","slot":{"data":{"clip_id":"7","follow":null,"id":"31","launch_quantize":{"grid":"0","phase":"0"}},"type_name":"pulp.timeline.slot","version":1}},"type_name":"pulp.timeline.command.insert_slot","version":1}])",
        registry);
    REQUIRE_FALSE(invalid_follow);
    REQUIRE(invalid_follow.error().code == PersistenceErrorCode::InvalidSchema);
    REQUIRE(invalid_follow.error().path == "/0/data/slot/data/follow");

    auto missing_slots = deserialize_commands(
        R"([{"data":{"scene":{"data":{"id":"30","name":"launch"},"type_name":"pulp.timeline.scene","version":1},"sequence_id":"5"},"type_name":"pulp.timeline.command.insert_scene","version":1}])",
        registry);
    REQUIRE_FALSE(missing_slots);
    REQUIRE(missing_slots.error().code == PersistenceErrorCode::MissingField);
    REQUIRE(missing_slots.error().path == "/0/data/scene/data/slots");

    auto invalid_scene_anchor = deserialize_commands(
        R"([{"data":{"before_scene_id":"01","scene":{"data":{"id":"30","name":"launch","slots":[]},"type_name":"pulp.timeline.scene","version":1},"sequence_id":"5"},"type_name":"pulp.timeline.command.insert_scene","version":1}])",
        registry);
    REQUIRE_FALSE(invalid_scene_anchor);
    REQUIRE(invalid_scene_anchor.error().code == PersistenceErrorCode::InvalidNumber);
    REQUIRE(invalid_scene_anchor.error().path == "/0/data/before_scene_id");

    auto invalid_slot_anchor = deserialize_commands(
        R"([{"data":{"before_slot_id":"01","scene_id":"30","sequence_id":"5","slot":{"data":{"clip_id":"7","follow":{"choices":[],"grid":"0","repetitions":1},"id":"31","launch_quantize":{"grid":"0","phase":"0"}},"type_name":"pulp.timeline.slot","version":1}},"type_name":"pulp.timeline.command.insert_slot","version":1}])",
        registry);
    REQUIRE_FALSE(invalid_slot_anchor);
    REQUIRE(invalid_slot_anchor.error().code == PersistenceErrorCode::InvalidNumber);
    REQUIRE(invalid_slot_anchor.error().path == "/0/data/before_slot_id");
}

namespace {

// A clip whose content carries both notes and modifiers, so the envelopes below
// are built from bytes the encoder actually produced rather than from JSON
// written to match the decoder.
Project modifier_payload_project() {
    NoteModifier chance;
    chance.note_id = {10};
    chance.probability = 0x4000;
    NoteModifier ratcheted;
    ratcheted.note_id = {11};
    ratcheted.ratchet_count = 3;
    auto content = take(
        MidiContent::create({{{10}, {0}, {25}, 32768, 60, 0}, {{11}, {25}, {25}, 32768, 64, 0}},
                            {chance, ratcheted}, 0xABCDEF));
    auto value = take(Clip::create({7}, {0}, {100}, std::move(content)));
    auto track = take(Track::create({6}, "authored", {value}));
    auto sequence = take(Sequence::create({5}, "root", TickDuration{100}, {track}));
    return take(Project::create(ProjectInput{{1}, "modifier payloads", 12, {5}, {}, {sequence}}));
}

} // namespace

TEST_CASE("A note-content envelope without the modifier fields still decodes") {
    const auto registry = builtins();
    const auto snapshot = take(serialize_project(modifier_payload_project(), registry)).json;
    const auto parsed = take(parse_json(snapshot));
    const auto& sequence = member(member(parsed->root(), "data"), "sequences").array[0];
    const auto& track = member(member(sequence, "data"), "tracks").array[0];
    const auto& clip = member(member(track, "data"), "clips").array[0];
    const auto& content = member(member(clip, "data"), "content");
    const auto notes = std::string(parsed->raw(member(member(content, "data"), "notes")));
    const auto modifiers = std::string(parsed->raw(member(member(content, "data"), "modifiers")));

    // The shape every envelope written before the modifier fields existed has.
    // Command decode gates on exact version equality with no migration edge, so
    // this has to keep decoding at version 1 or every persisted journal breaks.
    const auto legacy = "[" +
                        envelope("pulp.timeline.command.replace_note_content",
                                 R"({"clip_id":"7","expected":)" + notes + R"(,"replacement":)" +
                                     notes + R"(,"sequence_id":"5","track_id":"6"})") +
                        "]";
    const auto decoded = take(deserialize_commands(legacy, registry));
    REQUIRE(decoded.size() == 1);
    const auto& replace = std::get<ReplaceNoteContent>(decoded[0]);
    REQUIRE(replace.expected.size() == 2);
    REQUIRE(replace.replacement.size() == 2);
    CHECK(replace.expected[0].id == ItemId{10});
    CHECK(replace.expected_modifiers.empty());
    CHECK(replace.replacement_modifiers.empty());

    // The same envelope with the fields present, so the empty vectors above are
    // an absent field rather than a decoder that never reads one.
    const auto current =
        "[" +
        envelope("pulp.timeline.command.replace_note_content",
                 R"({"clip_id":"7","expected":)" + notes + R"(,"expected_modifiers":)" + modifiers +
                     R"(,"replacement":)" + notes + R"(,"replacement_modifiers":)" + modifiers +
                     R"(,"sequence_id":"5","track_id":"6"})") +
        "]";
    const auto with_modifiers = take(deserialize_commands(current, registry));
    REQUIRE(with_modifiers.size() == 1);
    const auto& carried = std::get<ReplaceNoteContent>(with_modifiers[0]);
    REQUIRE(carried.expected_modifiers.size() == 2);
    REQUIRE(carried.replacement_modifiers.size() == 2);
    CHECK(carried.replacement_modifiers[0].note_id == ItemId{10});
    CHECK(carried.replacement_modifiers[0].probability == 0x4000);
    CHECK(carried.replacement_modifiers[1].note_id == ItemId{11});
    CHECK(carried.replacement_modifiers[1].ratchet_count == 3);

    // A modifier array cannot outgrow the notes it annotates.
    const auto overlong =
        "[" +
        envelope("pulp.timeline.command.replace_note_content",
                 R"({"clip_id":"7","expected":[],"expected_modifiers":)" + modifiers +
                     R"(,"replacement":)" + notes + R"(,"sequence_id":"5","track_id":"6"})") +
        "]";
    auto rejected = deserialize_commands(overlong, registry);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().code == PersistenceErrorCode::LimitExceeded);
}

namespace {

// The same clip with note ten raised an octave, so the replacement array below
// is encoder output too rather than JSON written to match the decoder.
Project moved_payload_project() {
    auto content = take(
        MidiContent::create({{{10}, {0}, {25}, 32768, 72, 0}, {{11}, {25}, {25}, 32768, 64, 0}}));
    auto value = take(Clip::create({7}, {0}, {100}, std::move(content)));
    auto track = take(Track::create({6}, "authored", {value}));
    auto sequence = take(Sequence::create({5}, "root", TickDuration{100}, {track}));
    return take(Project::create(ProjectInput{{1}, "moved payloads", 12, {5}, {}, {sequence}}));
}

// Both identities survive, but their storage order reverses because the notes
// cross in time. This is the case independently canonicalized command arrays
// used to mis-pair during decode.
Project crossed_payload_project() {
    auto content = take(
        MidiContent::create({{{10}, {30}, {25}, 32768, 60, 0}, {{11}, {0}, {25}, 32768, 64, 0}}));
    auto value = take(Clip::create({7}, {0}, {100}, std::move(content)));
    auto track = take(Track::create({6}, "authored", {value}));
    auto sequence = take(Sequence::create({5}, "root", TickDuration{100}, {track}));
    return take(Project::create(ProjectInput{{1}, "crossed payloads", 12, {5}, {}, {sequence}}));
}

// Returns a copy of the clip's encoded note array, so the caller holds bytes
// rather than a view into a parse that ends with this call.
std::string clip_notes_json(const Project& project, const SchemaRegistry& registry) {
    const auto snapshot = take(serialize_project(project, registry)).json;
    const auto parsed = take(parse_json(snapshot));
    const auto& sequence = member(member(parsed->root(), "data"), "sequences").array[0];
    const auto& track = member(member(sequence, "data"), "tracks").array[0];
    const auto& clip = member(member(track, "data"), "clips").array[0];
    const auto& content = member(member(clip, "data"), "content");
    return std::string(parsed->raw(member(member(content, "data"), "notes")));
}

} // namespace

TEST_CASE("A set-note-events envelope reduces through the authoritative document session") {
    const auto registry = builtins();
    const auto before = clip_notes_json(modifier_payload_project(), registry);
    const auto after = clip_notes_json(moved_payload_project(), registry);

    const auto batch = "[" +
                       envelope("pulp.timeline.command.set_note_events",
                                R"({"clip_id":"7","expected":)" + before + R"(,"replacement":)" +
                                    after + R"(,"sequence_id":"5","track_id":"6"})") +
                       "]";
    auto commands = take(deserialize_commands(batch, registry));
    REQUIRE(commands.size() == 1);
    const auto& decoded = std::get<SetNoteEvents>(commands[0]);
    REQUIRE(decoded.expected.size() == 2);
    REQUIRE(decoded.replacement.size() == 2);
    CHECK(decoded.expected[0].pitch == 60);
    CHECK(decoded.replacement[0].pitch == 72);

    auto session = take(DocumentSession::create(modifier_payload_project()));
    auto writer = take(session->register_writer());
    Transaction submitted;
    submitted.id = writer.allocate_transaction_id();
    submitted.expected_revision = session->revision();
    submitted.commands.push_back({writer.allocate_command_id(), std::move(commands[0])});
    REQUIRE(session->submit(writer, std::move(submitted)));

    const auto& content = std::get<MidiContent>(
        session->snapshot()->find_sequence({5})->find_track({6})->find_clip({7})->content());
    REQUIRE(content.notes().size() == 2);
    CHECK(content.notes()[0].id == ItemId{10});
    CHECK(content.notes()[0].pitch == 72);
    CHECK(content.notes()[1].pitch == 64);
    // The payload is notes, and the document's modifiers and seed are not in it.
    CHECK(content.modifier_seed() == 0xABCDEF);
    REQUIRE(content.modifiers().size() == 2);
    REQUIRE(content.modifier_for({10}) != nullptr);
    CHECK(content.modifier_for({10})->probability == 0x4000);
    REQUIRE(content.modifier_for({11}) != nullptr);
    CHECK(content.modifier_for({11})->ratchet_count == 3);

    // Command decode gates on exact version equality and has no upgrade hook, so
    // this type is pinned at 1 the same way every other command is. A future
    // widening has to arrive as optional fields, not a version.
    auto bumped = deserialize_commands("[" +
                                           envelope("pulp.timeline.command.set_note_events",
                                                    R"({"clip_id":"7","expected":)" + before +
                                                        R"(,"replacement":)" + after +
                                                        R"(,"sequence_id":"5","track_id":"6"})",
                                                    2) +
                                           "]",
                                       registry);
    REQUIRE_FALSE(bumped);
    CHECK(bumped.error().code == PersistenceErrorCode::UnsupportedSchemaVersion);
}

TEST_CASE("Persisted set-note-events pairs identities when edited notes cross in time") {
    const auto registry = builtins();
    const auto before_project = modifier_payload_project();
    const auto after_project = crossed_payload_project();
    const auto before = clip_notes_json(before_project, registry);
    const auto after = clip_notes_json(after_project, registry);

    const auto batch =
        "[" + envelope("pulp.timeline.command.set_note_events",
                       R"({"clip_id":"7","expected":)" + before + R"(,"replacement":)" +
                           after + R"(,"sequence_id":"5","track_id":"6"})") +
        "]";
    auto commands = take(deserialize_commands(batch, registry));
    REQUIRE(commands.size() == 1);
    const auto& decoded = std::get<SetNoteEvents>(commands[0]);
    REQUIRE(decoded.expected.size() == 2);
    REQUIRE(decoded.replacement.size() == 2);
    CHECK(decoded.expected[0].id == ItemId{10});
    CHECK(decoded.replacement[0].id == ItemId{10});
    CHECK(decoded.expected[1].id == ItemId{11});
    CHECK(decoded.replacement[1].id == ItemId{11});

    auto session = take(DocumentSession::create(before_project));
    auto writer = take(session->register_writer());
    Transaction submitted;
    submitted.id = writer.allocate_transaction_id();
    submitted.expected_revision = session->revision();
    submitted.commands.push_back({writer.allocate_command_id(), std::move(commands[0])});
    REQUIRE(session->submit(writer, std::move(submitted)));

    const auto notes = [&]() -> std::span<const NoteEvent> {
        const auto* sequence = session->snapshot()->find_sequence({5});
        const auto* track = sequence->find_track({6});
        const auto* clip = track->find_clip({7});
        return std::get<MidiContent>(clip->content()).notes();
    };
    REQUIRE(notes().size() == 2);
    CHECK(notes()[0].id == ItemId{11});
    CHECK(notes()[0].start == TickPosition{0});
    CHECK(notes()[1].id == ItemId{10});
    CHECK(notes()[1].start == TickPosition{30});
    CHECK(clip_notes_json(*session->snapshot(), registry) == after);

    REQUIRE(session->undo(writer));
    REQUIRE(notes().size() == 2);
    CHECK(notes()[0].id == ItemId{10});
    CHECK(notes()[0].start == TickPosition{0});
    CHECK(notes()[1].id == ItemId{11});
    CHECK(notes()[1].start == TickPosition{25});
    CHECK(clip_notes_json(*session->snapshot(), registry) == before);

    REQUIRE(session->redo(writer));
    REQUIRE(notes().size() == 2);
    CHECK(notes()[0].id == ItemId{11});
    CHECK(notes()[0].start == TickPosition{0});
    CHECK(notes()[1].id == ItemId{10});
    CHECK(notes()[1].start == TickPosition{30});
    CHECK(clip_notes_json(*session->snapshot(), registry) == after);
}

TEST_CASE("Decoded command batch reduces through the authoritative document session") {
    const auto registry = builtins();
    auto commands = take(deserialize_commands(
        R"([{"data":{"expected":true,"replacement":false,"sequence_id":"5","track_id":"6"},"type_name":"pulp.timeline.command.set_record_arm","version":1}])",
        registry));
    auto session = take(DocumentSession::create(command_payload_project()));
    auto writer = take(session->register_writer());
    Transaction transaction;
    transaction.id = writer.allocate_transaction_id();
    transaction.expected_revision = session->revision();
    transaction.commands.push_back({writer.allocate_command_id(), std::move(commands[0])});

    REQUIRE(session->submit(writer, std::move(transaction)));
    REQUIRE_FALSE(session->snapshot()->find_sequence({5})->find_track({6})->record_armed());
}

TEST_CASE("Typed move-track JSON reads an absent endpoint as the last position") {
    const auto registry = builtins();
    const auto batch =
        "[" +
        envelope("pulp.timeline.command.move_track", R"({"sequence_id":"5","track_id":"6"})") + "]";
    const auto commands = take(deserialize_commands(batch, registry));
    REQUIRE(commands.size() == 1);
    const auto& move = std::get<MoveTrack>(commands[0]);
    REQUIRE_FALSE(move.expected_before_track_id.has_value());
    REQUIRE_FALSE(move.replacement_before_track_id.has_value());

    // A non-string endpoint is a decode failure, not a silent empty position.
    const auto malformed = "[" +
                           envelope("pulp.timeline.command.move_track",
                                    R"({"expected_before_track_id":34,"sequence_id":"5",)"
                                    R"("track_id":"6"})") +
                           "]";
    auto rejected = deserialize_commands(malformed, registry);
    REQUIRE_FALSE(rejected);
}
