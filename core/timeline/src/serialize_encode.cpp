#include <pulp/timeline/serialize.hpp>

#include "asset_schema_policy.hpp"
#include "clip_schema_policy.hpp"
#include "chord_scale_names.hpp"
#include "document_enum_names.hpp"
#include "project_schema_policy.hpp"
#include "project_state_access.hpp"
#include "schema_json_write_internal.hpp"
#include "sequence_schema_policy.hpp"
#include "serialize_internal.hpp"
#include "track_schema_policy.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <limits>

namespace pulp::timeline {
namespace {

template <typename T>
runtime::Result<T, PersistenceError> fail(PersistenceErrorCode code, std::string path = {},
                                          std::size_t byte_offset = 0, std::uint64_t actual = 0,
                                          std::uint64_t limit = 0) {
    return runtime::Result<T, PersistenceError>(runtime::Err(
        PersistenceError{code, byte_offset, actual, limit, std::move(path), std::nullopt}));
}

class JsonWriter {
  public:
    explicit JsonWriter(std::size_t maximum) : maximum_(maximum) {}

    bool append(std::string_view text) {
        if (failed_)
            return false;
        if (text.size() > maximum_ - std::min(maximum_, output_.size())) {
            failed_ = true;
            const auto room = std::numeric_limits<std::uint64_t>::max() - output_.size();
            actual_ = text.size() > room ? std::numeric_limits<std::uint64_t>::max()
                                         : output_.size() + text.size();
            return false;
        }
        output_.append(text);
        return true;
    }

    bool character(char value) {
        return append(std::string_view(&value, 1));
    }

    bool quoted(std::string_view value) {
        return detail::append_quoted_json_string(
            value, [this](std::string_view text) { return append(text); });
    }

    bool u64(std::uint64_t value, bool quoted_value = false) {
        char buffer[32];
        const auto encoded = std::to_chars(buffer, buffer + sizeof(buffer), value);
        return (!quoted_value || character('"')) &&
               append(std::string_view(buffer, encoded.ptr - buffer)) &&
               (!quoted_value || character('"'));
    }

    bool i64(std::int64_t value, bool quoted_value = false) {
        char buffer[32];
        const auto encoded = std::to_chars(buffer, buffer + sizeof(buffer), value);
        return (!quoted_value || character('"')) &&
               append(std::string_view(buffer, encoded.ptr - buffer)) &&
               (!quoted_value || character('"'));
    }

    bool failed() const noexcept {
        return failed_;
    }
    std::size_t remaining() const noexcept {
        return maximum_ - output_.size();
    }
    PersistenceError error() const {
        return PersistenceError{PersistenceErrorCode::OutputLimitExceeded, 0, actual_, maximum_,
                                "/"};
    }
    std::string take() {
        return std::move(output_);
    }

  private:
    std::size_t maximum_ = 0;
    std::string output_;
    bool failed_ = false;
    std::uint64_t actual_ = 0;
};

struct EncodeContext {
    JsonWriter writer;
    const SchemaRegistry& registry;
    bool opaque = false;
    std::optional<PersistenceError> failure;
};

template <typename DataFn>
bool write_envelope(EncodeContext& context, std::string_view type_name, std::uint32_t version,
                    DataFn&& write_data) {
    return context.writer.append("{\"data\":") && write_data() &&
           context.writer.append(",\"type_name\":") && context.writer.quoted(type_name) &&
           context.writer.append(",\"version\":") && context.writer.u64(version) &&
           context.writer.character('}');
}

const char* storage_name(AssetStoragePolicy value) noexcept {
    switch (value) {
    case AssetStoragePolicy::External:
        return "external";
    case AssetStoragePolicy::Embedded:
        return "embedded";
    case AssetStoragePolicy::PreferEmbedded:
        return "prefer_embedded";
    }
    return "external";
}

const char* locator_name(AssetLocatorKind value) noexcept {
    return value == AssetLocatorKind::PackageRelative ? "package_relative" : "external_uri";
}

const char* item_kind_name(ItemKind value) noexcept {
    switch (value) {
    case ItemKind::Project:
        return "project";
    case ItemKind::Asset:
        return "asset";
    case ItemKind::Sequence:
        return "sequence";
    case ItemKind::Track:
        return "track";
    case ItemKind::Clip:
        return "clip";
    case ItemKind::Note:
        return "note";
    case ItemKind::MidiLane:
        return "midi_lane";
    case ItemKind::MidiLanePoint:
        return "midi_lane_point";
    case ItemKind::DevicePlacement:
        return "device_placement";
    case ItemKind::AutomationLane:
        return "automation_lane";
    case ItemKind::AutomationPoint:
        return "automation_point";
    case ItemKind::Modulator:
        return "modulator";
    case ItemKind::MacroControl:
        return "macro_control";
    case ItemKind::ModulationRoute:
        return "modulation_route";
    case ItemKind::TakeLane:
        return "take_lane";
    case ItemKind::Take:
        return "take";
    case ItemKind::Marker:
        return "marker";
    case ItemKind::Region:
        return "region";
    case ItemKind::Scene:
        return "scene";
    case ItemKind::Slot:
        return "slot";
    }
    return "project";
}

bool write_rate(EncodeContext& context, timebase::RationalRate rate) {
    return context.writer.append("{\"denominator\":") &&
           context.writer.u64(rate.denominator, true) && context.writer.append(",\"numerator\":") &&
           context.writer.u64(rate.numerator, true) && context.writer.character('}');
}

bool write_tempo_map(EncodeContext& context, const timebase::TempoMap& map) {
    if (!context.writer.character('['))
        return false;
    for (std::size_t index = 0; index < map.points().size(); ++index) {
        const auto& point = map.points()[index];
        if ((index != 0 && !context.writer.character(',')) ||
            !context.writer.append("{\"bpm_bits\":") ||
            !context.writer.u64(std::bit_cast<std::uint64_t>(point.bpm), true) ||
            !context.writer.append(",\"curve\":") ||
            !context.writer.quoted(point.curve_to_next == timebase::TempoCurve::LinearInTicks
                                       ? "linear_in_ticks"
                                       : "constant") ||
            !context.writer.append(",\"tick\":") || !context.writer.i64(point.tick.value, true) ||
            !context.writer.character('}'))
            return false;
    }
    return context.writer.character(']');
}

bool write_meter_map(EncodeContext& context, const timebase::MeterMap& map) {
    if (!context.writer.character('['))
        return false;
    for (std::size_t index = 0; index < map.points().size(); ++index) {
        const auto& point = map.points()[index];
        if ((index != 0 && !context.writer.character(',')) ||
            !context.writer.append("{\"denominator\":") ||
            !context.writer.u64(static_cast<std::uint32_t>(point.signature.denominator)) ||
            !context.writer.append(",\"numerator\":") ||
            !context.writer.u64(static_cast<std::uint32_t>(point.signature.numerator)) ||
            !context.writer.append(",\"tick\":") || !context.writer.i64(point.tick.value, true) ||
            !context.writer.character('}'))
            return false;
    }
    return context.writer.character(']');
}

bool write_locator(EncodeContext& context, const AssetLocator& locator) {
    return context.writer.append("{\"hint\":") && context.writer.quoted(locator.hint) &&
           context.writer.append(",\"kind\":") &&
           context.writer.quoted(locator_name(locator.kind)) && context.writer.character('}');
}

bool write_representation(EncodeContext& context, const AssetRepresentation& representation) {
    return write_envelope(context, "pulp.timeline.asset_representation", 1, [&] {
        if (!context.writer.append("{\"content_hash\":") ||
            !context.writer.quoted(representation.content_hash.to_hex()) ||
            !context.writer.append(",\"locators\":["))
            return false;
        for (std::size_t index = 0; index < representation.locators.size(); ++index) {
            if ((index != 0 && !context.writer.character(',')) ||
                !write_locator(context, representation.locators[index]))
                return false;
        }
        return context.writer.append("],\"role\":") && context.writer.quoted(representation.role) &&
               context.writer.append(",\"storage_policy\":") &&
               context.writer.quoted(storage_name(representation.storage_policy)) &&
               context.writer.character('}');
    });
}

bool write_loop_info(EncodeContext& context, const AudioLoopInfo& loop) {
    if (!context.writer.character('{'))
        return false;
    bool has_member = false;
    const auto member = [&](std::string_view name) {
        if (has_member && !context.writer.character(','))
            return false;
        has_member = true;
        return context.writer.quoted(name) && context.writer.character(':');
    };
    if (loop.active_range &&
        (!member("in_marker_frame") || !context.writer.u64(loop.active_range->start_frame, true)))
        return false;
    if (!member("meter_denominator") ||
        !context.writer.u64(static_cast<std::uint32_t>(loop.meter.denominator)) ||
        !member("meter_numerator") ||
        !context.writer.u64(static_cast<std::uint32_t>(loop.meter.numerator)))
        return false;
    if (loop.musical_length &&
        (!member("musical_length_ticks") || !context.writer.i64(loop.musical_length->value, true)))
        return false;
    if (!member("one_shot") || !context.writer.append(loop.one_shot ? "true" : "false"))
        return false;
    if (loop.active_range &&
        (!member("out_marker_frame") || !context.writer.u64(loop.active_range->end_frame, true)))
        return false;
    if (!member("points") || !context.writer.character('['))
        return false;
    for (std::size_t index = 0; index < loop.points.size(); ++index) {
        const auto& point = loop.points[index];
        if ((index != 0 && !context.writer.character(',')) ||
            !context.writer.append("{\"frame\":") || !context.writer.u64(point.frame, true) ||
            !context.writer.append(",\"kind\":") ||
            !context.writer.quoted(point.kind == AudioLoopPointKind::Manual ? "manual"
                                                                            : "automatic") ||
            !context.writer.character('}'))
            return false;
    }
    if (!context.writer.character(']'))
        return false;
    if (loop.root_note && (!member("root_note") || !context.writer.u64(*loop.root_note)))
        return false;
    if (!member("tags") || !context.writer.character('['))
        return false;
    for (std::size_t index = 0; index < loop.tags.size(); ++index)
        if ((index != 0 && !context.writer.character(',')) ||
            !context.writer.quoted(loop.tags[index]))
            return false;
    return context.writer.append("]}");
}

bool write_asset(EncodeContext& context, const MediaAsset& asset) {
    return write_envelope(
        context, "pulp.timeline.asset", detail::asset_schema_policy.current_version, [&] {
            if (!context.writer.append("{\"content_hash\":") ||
                !context.writer.quoted(asset.content_hash.to_hex()) ||
                !context.writer.append(",\"frame_count\":") ||
                !context.writer.u64(asset.frame_count, true) ||
                !context.writer.append(",\"id\":") || !context.writer.u64(asset.id.value, true) ||
                !context.writer.append(",\"locators\":["))
                return false;
            for (std::size_t index = 0; index < asset.locators.size(); ++index) {
                if ((index != 0 && !context.writer.character(',')) ||
                    !write_locator(context, asset.locators[index]))
                    return false;
            }
            if (!context.writer.character(']'))
                return false;
            if (asset.loop_info && (!context.writer.append(",\"loop_info\":") ||
                                    !write_loop_info(context, *asset.loop_info)))
                return false;
            if (!context.writer.append(",\"name\":") || !context.writer.quoted(asset.name) ||
                !context.writer.append(",\"representations\":["))
                return false;
            for (std::size_t index = 0; index < asset.representations.size(); ++index) {
                if ((index != 0 && !context.writer.character(',')) ||
                    !write_representation(context, asset.representations[index]))
                    return false;
            }
            return context.writer.append("],\"sample_rate\":") &&
                   write_rate(context, asset.sample_rate) &&
                   context.writer.append(",\"storage_policy\":") &&
                   context.writer.quoted(storage_name(asset.storage_policy)) &&
                   context.writer.character('}');
        });
}

// Every alternative owes an envelope. A content kind that falls off the end of
// this dispatch is a clip saved without its payload, so the visit is exhaustive
// by construction rather than by a trailing else.
bool write_content(EncodeContext& context, const ClipContent& content) {
    return std::visit(
        ClipContentCases{
            [&](const EmptyContent&) {
                return write_envelope(context, "pulp.timeline.content.empty", 1,
                                      [&] { return context.writer.append("{}"); });
            },
            [&](const MediaRef& media) {
                return write_envelope(context, "pulp.timeline.content.media", 1, [&] {
                    return context.writer.append("{\"asset_id\":") &&
                           context.writer.u64(media.asset_id.value, true) &&
                           context.writer.append(",\"frame_count\":") &&
                           context.writer.u64(media.frame_count, true) &&
                           context.writer.append(",\"source_start\":") &&
                           context.writer.i64(media.source_start.value, true) &&
                           context.writer.character('}');
                });
            },
            [&](const MidiContent& note_content) {
                return write_envelope(context, "pulp.timeline.content.notes", 3, [&] {
                    if (!context.writer.append("{\"lanes\":["))
                        return false;
                    for (std::size_t lane_index = 0; lane_index < note_content.lanes().size();
                         ++lane_index) {
                        const auto& lane = note_content.lanes()[lane_index];
                        if ((lane_index != 0 && !context.writer.character(',')) ||
                            !context.writer.append("{\"bank\":") ||
                            !context.writer.u64(lane.address.bank) ||
                            !context.writer.append(",\"channel\":") ||
                            !context.writer.u64(lane.address.channel) ||
                            !context.writer.append(",\"group\":") ||
                            !context.writer.u64(lane.address.group) ||
                            !context.writer.append(",\"id\":") ||
                            !context.writer.u64(lane.id.value, true) ||
                            !context.writer.append(",\"index\":") ||
                            !context.writer.u64(lane.address.index) ||
                            !context.writer.append(",\"points\":["))
                            return false;
                        for (std::size_t point_index = 0; point_index < lane.points.size();
                             ++point_index) {
                            const auto& point = lane.points[point_index];
                            if ((point_index != 0 && !context.writer.character(',')) ||
                                !context.writer.append("{\"id\":") ||
                                !context.writer.u64(point.id.value, true) ||
                                !context.writer.append(",\"position_ticks\":") ||
                                !context.writer.i64(point.position.value, true) ||
                                !context.writer.append(",\"value\":") ||
                                !context.writer.u64(point.value) || !context.writer.character('}'))
                                return false;
                        }
                        if (!context.writer.append("],\"status\":") ||
                            !context.writer.u64(lane.address.status) ||
                            !context.writer.character('}'))
                            return false;
                    }
                    if (!context.writer.append("],\"modifier_seed\":") ||
                        !context.writer.u64(note_content.modifier_seed(), true) ||
                        !context.writer.append(",\"modifiers\":["))
                        return false;
                    for (std::size_t index = 0; index < note_content.modifiers().size(); ++index) {
                        const auto& modifier = note_content.modifiers()[index];
                        if ((index != 0 && !context.writer.character(',')) ||
                            !context.writer.append("{\"condition\":") ||
                            !context.writer.quoted(note_condition_name(modifier.condition)) ||
                            !context.writer.append(",\"condition_offset\":") ||
                            !context.writer.u64(modifier.condition_offset) ||
                            !context.writer.append(",\"condition_period\":") ||
                            !context.writer.u64(modifier.condition_period) ||
                            !context.writer.append(",\"note_id\":") ||
                            !context.writer.u64(modifier.note_id.value, true) ||
                            !context.writer.append(",\"probability\":") ||
                            !context.writer.u64(modifier.probability) ||
                            !context.writer.append(",\"ratchet_count\":") ||
                            !context.writer.u64(modifier.ratchet_count) ||
                            !context.writer.character('}'))
                            return false;
                    }
                    if (!context.writer.append("],\"notes\":["))
                        return false;
                    for (std::size_t index = 0; index < note_content.notes().size(); ++index) {
                        const auto& note = note_content.notes()[index];
                        if ((index != 0 && !context.writer.character(',')) ||
                            !context.writer.append("{\"channel\":") ||
                            !context.writer.u64(note.channel) ||
                            !context.writer.append(",\"duration_ticks\":") ||
                            !context.writer.i64(note.duration.value, true) ||
                            !context.writer.append(",\"id\":") ||
                            !context.writer.u64(note.id.value, true) ||
                            !context.writer.append(",\"pitch\":") ||
                            !context.writer.u64(note.pitch) ||
                            !context.writer.append(",\"start_ticks\":") ||
                            !context.writer.i64(note.start.value, true) ||
                            !context.writer.append(",\"velocity\":") ||
                            !context.writer.u64(note.velocity) || !context.writer.character('}'))
                            return false;
                    }
                    return context.writer.append("]}");
                });
            },
            [&](const RegisteredContent& registered) {
                return write_envelope(
                    context, registered.schema().type_name, registered.schema().version,
                    [&] { return context.writer.append(registered.canonical_payload_json()); });
            },
            [&](const OpaqueContent& unknown) {
                context.opaque = true;
                return context.writer.append(unknown.raw_json());
            },
            [&](const SequenceRef& reference) {
                return write_envelope(context, "pulp.timeline.content.sequence_ref", 1, [&] {
                    return context.writer.append("{\"sequence_id\":") &&
                           context.writer.u64(reference.sequence_id.value, true) &&
                           context.writer.append(",\"source_start\":") &&
                           context.writer.i64(reference.source_start.value, true) &&
                           context.writer.character('}');
                });
            },
        },
        content);
}

bool write_clip(EncodeContext& context, const Clip& clip) {
    return write_envelope(context, detail::clip_schema_policy.type_name,
                          detail::clip_schema_policy.current_version, [&] {
        const auto playback = clip.playback_properties();
        std::string_view time_conform;
        switch (clip.time_conform()) {
            case TimeConform::None:
                time_conform = "none";
                break;
            case TimeConform::Resample:
                time_conform = "resample";
                break;
            case TimeConform::Stretch:
                time_conform = "stretch";
                break;
        }
        std::string_view fade_shape;
        switch (playback.fade_shape) {
            case ClipFadeShape::Linear:
                fade_shape = "linear";
                break;
            case ClipFadeShape::EqualPower:
                fade_shape = "equal_power";
                break;
        }
        if (!context.writer.append("{\"content\":") || !write_content(context, clip.content()) ||
            !context.writer.append(",\"fade_in_duration\":") ||
            !context.writer.u64(playback.fade_in_duration, true) ||
            !context.writer.append(",\"fade_out_duration\":") ||
            !context.writer.u64(playback.fade_out_duration, true) ||
            !context.writer.append(",\"fade_shape\":") ||
            !context.writer.quoted(fade_shape) ||
            !context.writer.append(",\"gain_linear_bits\":") ||
            !context.writer.u64(std::bit_cast<std::uint32_t>(playback.gain_linear), true) ||
            !context.writer.append(",\"id\":") || !context.writer.u64(clip.id().value, true) ||
            !context.writer.append(",\"time_conform\":") ||
            !context.writer.quoted(time_conform) ||
            !context.writer.append(",\"time_range\":"))
            return false;
        if (clip.time_anchor() == ClipTimeAnchor::Musical)
            return context.writer.append("{\"duration_ticks\":") &&
                   context.writer.i64(clip.duration().value, true) &&
                   context.writer.append(",\"kind\":\"musical\",\"start_ticks\":") &&
                   context.writer.i64(clip.start().value, true) && context.writer.append("}}");
        return context.writer.append("{\"kind\":\"absolute\",\"sample_count\":") &&
               context.writer.u64(clip.absolute_duration_samples(), true) &&
               context.writer.append(",\"sample_rate\":") &&
               write_rate(context, clip.absolute_sample_rate()) &&
               context.writer.append(",\"start_sample\":") &&
               context.writer.i64(clip.absolute_start().value, true) && context.writer.append("}}");
    });
}

bool write_device_placement(EncodeContext& context, const DevicePlacement& placement) {
    const auto& configuration = placement.configuration;
    const auto position = configuration.position == DeviceChainPosition::PreFader
                              ? "pre_fader"
                              : "post_fader";
    const auto slot_kind = [&] {
        switch (configuration.slot_kind) {
        case DeviceSlotKind::EventToEvent:
            return "event_to_event";
        case DeviceSlotKind::EventToAudio:
            return "event_to_audio";
        case DeviceSlotKind::AudioToAudio:
            return "audio_to_audio";
        }
        return "";
    }();
    const auto device_kind = [&] {
        switch (configuration.device_kind) {
        case DeviceKind::Unresolved:
            return "unresolved";
        case DeviceKind::BuiltIn:
            return "built_in";
        case DeviceKind::External:
            return "external";
        case DeviceKind::Generated:
            return "generated";
        }
        return "";
    }();
    return write_envelope(context, "pulp.timeline.device_placement", 2, [&] {
        if (!context.writer.append("{\"binding_key\":") ||
            !context.writer.quoted(configuration.binding_key) ||
            !context.writer.append(",\"bypassed\":") ||
            !context.writer.append(configuration.bypassed ? "true" : "false") ||
            !context.writer.append(",\"device_kind\":") ||
            !context.writer.quoted(device_kind) || !context.writer.append(",\"id\":") ||
            !context.writer.u64(placement.id.value, true) ||
            !context.writer.append(",\"position\":") || !context.writer.quoted(position) ||
            !context.writer.append(",\"slot_kind\":") || !context.writer.quoted(slot_kind))
            return false;
        if (placement.state_ref &&
            (!context.writer.append(",\"state_ref\":") ||
             !context.writer.quoted(placement.state_ref->to_hex())))
            return false;
        return context.writer.append(",\"wet_dry_bits\":") &&
               context.writer.u64(configuration.wet_dry_bits) && context.writer.character('}');
    });
}

bool write_automation_lane(EncodeContext& context, const AutomationLane& lane) {
    return write_envelope(context, "pulp.timeline.automation_lane", 1, [&] {
        if (!context.writer.append("{\"id\":") || !context.writer.u64(lane.id().value, true) ||
            !context.writer.append(",\"points\":["))
            return false;
        for (std::size_t index = 0; index < lane.curve().points().size(); ++index) {
            const auto& point = lane.curve().points()[index];
            if ((index != 0 && !context.writer.character(',')) ||
                !context.writer.append("{\"curvature_bits\":") ||
                !context.writer.u64(std::bit_cast<std::uint32_t>(point.curvature), true) ||
                !context.writer.append(",\"id\":") || !context.writer.u64(point.id.value, true) ||
                !context.writer.append(",\"interpolation\":") ||
                !context.writer.quoted(
                    point.interpolation == AutomationInterpolation::Hold ? "hold" : "continuous") ||
                !context.writer.append(",\"position_ticks\":") ||
                !context.writer.i64(point.position.value, true) ||
                !context.writer.append(",\"value_bits\":") ||
                !context.writer.u64(std::bit_cast<std::uint32_t>(point.value), true) ||
                !context.writer.character('}'))
                return false;
        }
        // Every alternative owes an envelope. A target kind that fell off the end
        // of this dispatch would be a lane saved without what it drives, so the
        // visit is exhaustive by construction rather than by a trailing else.
        return context.writer.append("],\"target\":") &&
               std::visit(AutomationTargetCases{
                              [&](const DeviceParameterTarget& target) {
                                  return write_envelope(
                                      context,
                                      "pulp.timeline.automation_target.device_parameter", 1, [&] {
                                          return context.writer.append(
                                                     "{\"device_placement_id\":") &&
                                                 context.writer.u64(
                                                     target.device_placement_id.value, true) &&
                                                 context.writer.append(",\"parameter_id\":") &&
                                                 context.writer.u64(target.param_id) &&
                                                 context.writer.character('}');
                                      });
                              },
                              [&](const TrackMixerTarget& target) {
                                  return write_envelope(
                                      context, "pulp.timeline.automation_target.track_mixer", 1,
                                      [&] {
                                          return context.writer.append("{\"parameter\":") &&
                                                 context.writer.quoted(
                                                     track_mixer_parameter_name(target.parameter)) &&
                                                 context.writer.character('}');
                                      });
                              },
                          },
                          lane.target()) &&
               context.writer.character('}');
    });
}

// A target's envelope. Modulation and automation address the same parameters,
// so the two share one spelling on the wire; what differs is the entity that
// carries it. Every alternative owes an envelope: a target kind that fell off
// the end of this dispatch would be a route saved without what it drives, so
// the visit is exhaustive by construction rather than by a trailing else.
bool write_modulation_target(EncodeContext& context, const ModulationTarget& target) {
    return std::visit(
        ModulationTargetCases{
            [&](const DeviceParameterTarget& device) {
                return write_envelope(
                    context, "pulp.timeline.automation_target.device_parameter", 1, [&] {
                        return context.writer.append("{\"device_placement_id\":") &&
                               context.writer.u64(device.device_placement_id.value, true) &&
                               context.writer.append(",\"parameter_id\":") &&
                               context.writer.u64(device.param_id) &&
                               context.writer.character('}');
                    });
            },
            [&](const TrackMixerTarget& mixer) {
                return write_envelope(
                    context, "pulp.timeline.automation_target.track_mixer", 1, [&] {
                        return context.writer.append("{\"parameter\":") &&
                               context.writer.quoted(
                                   track_mixer_parameter_name(mixer.parameter)) &&
                               context.writer.character('}');
                    });
            },
        },
        target);
}

bool write_modulator(EncodeContext& context, const Modulator& modulator) {
    return write_envelope(context, "pulp.timeline.modulator", 1, [&] {
        return context.writer.append("{\"id\":") && context.writer.u64(modulator.id.value, true) &&
               context.writer.append(",\"kind\":") &&
               context.writer.quoted(modulator_kind_name(modulator.kind)) &&
               context.writer.append(",\"name\":") && context.writer.quoted(modulator.name) &&
               context.writer.character('}');
    });
}

bool write_macro_control(EncodeContext& context, const MacroControl& macro) {
    return write_envelope(context, "pulp.timeline.macro_control", 1, [&] {
        return context.writer.append("{\"id\":") && context.writer.u64(macro.id.value, true) &&
               context.writer.append(",\"name\":") && context.writer.quoted(macro.name) &&
               context.writer.append(",\"value_bits\":") &&
               context.writer.u64(std::bit_cast<std::uint32_t>(macro.value), true) &&
               context.writer.character('}');
    });
}

bool write_modulation_route(EncodeContext& context, const ModulationRoute& route) {
    return write_envelope(context, "pulp.timeline.modulation_route", 1, [&] {
        return context.writer.append("{\"depth_bits\":") &&
               context.writer.u64(std::bit_cast<std::uint32_t>(route.depth), true) &&
               context.writer.append(",\"enabled\":") &&
               context.writer.append(route.enabled ? "true" : "false") &&
               context.writer.append(",\"id\":") && context.writer.u64(route.id.value, true) &&
               context.writer.append(",\"source_id\":") &&
               context.writer.u64(route.source.id.value, true) &&
               context.writer.append(",\"source_kind\":") &&
               context.writer.quoted(modulation_source_kind_name(route.source.kind)) &&
               context.writer.append(",\"target\":") &&
               write_modulation_target(context, route.target) && context.writer.character('}');
    });
}

bool write_take(EncodeContext& context, const Take& take) {
    return write_envelope(context, "pulp.timeline.take", 1, [&] {
        return context.writer.append("{\"asset_id\":") &&
               context.writer.u64(take.media().asset_id.value, true) &&
               context.writer.append(",\"frame_count\":") &&
               context.writer.u64(take.media().frame_count, true) &&
               context.writer.append(",\"id\":") && context.writer.u64(take.id().value, true) &&
               context.writer.append(",\"placement_start\":") &&
               context.writer.i64(take.placement_start().value, true) &&
               context.writer.append(",\"sample_rate\":") &&
               write_rate(context, take.sample_rate()) &&
               context.writer.append(",\"source_start\":") &&
               context.writer.i64(take.media().source_start.value, true) &&
               context.writer.character('}');
    });
}

bool write_take_lane(EncodeContext& context, const TakeLane& lane) {
    return write_envelope(context, "pulp.timeline.take_lane", 2, [&] {
        if (!context.writer.append("{\"comp_segments\":["))
            return false;
        for (std::size_t index = 0; index < lane.comp_segments().size(); ++index) {
            const auto& segment = lane.comp_segments()[index];
            if ((index != 0 && !context.writer.character(',')) ||
                !context.writer.append("{\"sample_count\":") ||
                !context.writer.u64(segment.range.sample_count, true) ||
                !context.writer.append(",\"sample_rate\":") ||
                !write_rate(context, segment.range.sample_rate) ||
                !context.writer.append(",\"start\":") ||
                !context.writer.i64(segment.range.start.value, true) ||
                !context.writer.append(",\"take_id\":") ||
                !context.writer.u64(segment.take_id.value, true) || !context.writer.character('}'))
                return false;
        }
        if (!context.writer.append("],\"id\":") || !context.writer.u64(lane.id().value, true) ||
            !context.writer.append(",\"name\":") || !context.writer.quoted(lane.name()) ||
            !context.writer.append(",\"takes\":["))
            return false;
        for (std::size_t index = 0; index < lane.takes().size(); ++index)
            if ((index != 0 && !context.writer.character(',')) ||
                !write_take(context, lane.takes()[index]))
                return false;
        return context.writer.append("]}");
    });
}

// A tuning object always carries all four members, writing the unused hashes as
// null. The object is only ever reached through an optional member that is
// omitted entirely when the document states no tuning, so a fixed inner shape
// costs nothing and keeps the decoder from having to distinguish "no keyboard
// map" from "member forgotten".
bool write_tuning(EncodeContext& context, const TuningReference& tuning) {
    const auto system = detail::tuning_system_name(tuning.system);
    if (system.empty() || !context.writer.append("{\"keyboard_map_content\":"))
        return false;
    if (tuning.keyboard_map_content
            ? !context.writer.quoted(tuning.keyboard_map_content->to_hex())
            : !context.writer.append("null"))
        return false;
    if (!context.writer.append(",\"reference_pitch_millihertz\":") ||
        !context.writer.u64(tuning.reference_pitch_millihertz) ||
        !context.writer.append(",\"scale_content\":"))
        return false;
    if (tuning.scale_content ? !context.writer.quoted(tuning.scale_content->to_hex())
                             : !context.writer.append("null"))
        return false;
    return context.writer.append(",\"system\":") && context.writer.quoted(system) &&
           context.writer.character('}');
}

bool write_track(EncodeContext& context, const Track& track) {
    return write_envelope(
        context, detail::track_schema_policy.type_name, detail::track_schema_policy.current_version,
        [&] {
            if (!context.writer.append("{\"active_take_lane_id\":") ||
                !context.writer.u64(track.active_take_lane_id().value, true) ||
                !context.writer.append(",\"automation_lanes\":["))
                return false;
            for (std::size_t index = 0; index < track.automation_lanes().size(); ++index)
                if ((index != 0 && !context.writer.character(',')) ||
                    !write_automation_lane(context, track.automation_lanes()[index]))
                    return false;
            if (!context.writer.append("],\"clips\":["))
                return false;
            for (std::size_t index = 0; index < track.clips().size(); ++index)
                if ((index != 0 && !context.writer.character(',')) ||
                    !write_clip(context, track.clips()[index]))
                    return false;
            if (!context.writer.append("],\"device_chain\":["))
                return false;
            for (std::size_t index = 0; index < track.device_chain().size(); ++index)
                if ((index != 0 && !context.writer.character(',')) ||
                    !write_device_placement(context, track.device_chain()[index]))
                    return false;
            if (!context.writer.character(']'))
                return false;
            if (track.freeze()) {
                const auto& freeze = *track.freeze();
                if (!context.writer.append(",\"freeze\":{\"asset_id\":") ||
                    !context.writer.u64(freeze.media.asset_id.value, true) ||
                    !context.writer.append(",\"frame_count\":") ||
                    !context.writer.u64(freeze.media.frame_count, true) ||
                    !context.writer.append(",\"placement_start\":") ||
                    !context.writer.i64(freeze.placement_start.value, true) ||
                    !context.writer.append(",\"render_plan_hash\":") ||
                    !context.writer.quoted(freeze.render_plan_hash.to_hex()) ||
                    !context.writer.append(",\"sample_rate\":") ||
                    !write_rate(context, freeze.sample_rate) ||
                    !context.writer.append(",\"source_start\":") ||
                    !context.writer.i64(freeze.media.source_start.value, true) ||
                    !context.writer.character('}'))
                    return false;
            }
            if (!context.writer.append(",\"id\":") || !context.writer.u64(track.id().value, true))
                return false;
            // Empty modulation collections are written as absence, so a
            // document that authored no modulation stays byte-identical to its
            // pre-modulation form. `macros` sorts before `mixer`; the other two
            // sort after it, so this member interleaves with the mixer below.
            if (!track.macros().empty()) {
                if (!context.writer.append(",\"macros\":["))
                    return false;
                for (std::size_t index = 0; index < track.macros().size(); ++index)
                    if ((index != 0 && !context.writer.character(',')) ||
                        !write_macro_control(context, track.macros()[index]))
                        return false;
                if (!context.writer.character(']'))
                    return false;
            }
            // A default mixer is written as absence, so a document that never
            // touched a fader stays byte-identical to its pre-mixer form.
            const auto mixer = track.mixer();
            if (mixer != TrackMixer{}) {
                if (!context.writer.append(",\"mixer\":{\"gain_linear_bits\":") ||
                    !context.writer.u64(std::bit_cast<std::uint32_t>(mixer.gain_linear), true))
                    return false;
                if ((mixer.muted && !context.writer.append(",\"muted\":true")) ||
                    !context.writer.append(",\"pan_bits\":") ||
                    !context.writer.u64(std::bit_cast<std::uint32_t>(mixer.pan), true) ||
                    (mixer.phase_inverted &&
                     !context.writer.append(",\"phase_inverted\":true")) ||
                    (mixer.solo_safe && !context.writer.append(",\"solo_safe\":true")) ||
                    (mixer.soloed && !context.writer.append(",\"soloed\":true")) ||
                    !context.writer.character('}'))
                    return false;
            }
            if (!track.modulation_routes().empty()) {
                if (!context.writer.append(",\"modulation_routes\":["))
                    return false;
                for (std::size_t index = 0; index < track.modulation_routes().size(); ++index)
                    if ((index != 0 && !context.writer.character(',')) ||
                        !write_modulation_route(context, track.modulation_routes()[index]))
                        return false;
                if (!context.writer.character(']'))
                    return false;
            }
            if (!track.modulators().empty()) {
                if (!context.writer.append(",\"modulators\":["))
                    return false;
                for (std::size_t index = 0; index < track.modulators().size(); ++index)
                    if ((index != 0 && !context.writer.character(',')) ||
                        !write_modulator(context, track.modulators()[index]))
                        return false;
                if (!context.writer.character(']'))
                    return false;
            }
            if (!context.writer.append(",\"name\":") || !context.writer.quoted(track.name()) ||
                !context.writer.append(",\"record_armed\":") ||
                !context.writer.append(track.record_armed() ? "true" : "false") ||
                !context.writer.append(",\"take_lanes\":["))
                return false;
            for (std::size_t index = 0; index < track.take_lanes().size(); ++index)
                if ((index != 0 && !context.writer.character(',')) ||
                    !write_take_lane(context, track.take_lanes()[index]))
                    return false;
            if (!context.writer.character(']'))
                return false;
            if (track.tuning() && (!context.writer.append(",\"tuning\":") ||
                                   !write_tuning(context, *track.tuning())))
                return false;
            return context.writer.character('}');
        });
}

bool write_chord_scale_lane(EncodeContext& context, const ChordScaleLane& lane) {
    if (!context.writer.character('['))
        return false;
    for (std::size_t index = 0; index < lane.events().size(); ++index) {
        const auto& event = lane.events()[index];
        // Canonical order is alphabetical, so the bass and the extension mask
        // sort before chord_quality and the voicing hint sorts last. The
        // optional members are written as null rather than omitted: a v7 event
        // always carries every member, so the version gate stays a presence
        // test rather than a per-member guess.
        if ((index != 0 && !context.writer.character(',')) ||
            !context.writer.append("{\"chord_bass\":"))
            return false;
        if (event.chord_bass ? !context.writer.u64(*event.chord_bass)
                             : !context.writer.append("null"))
            return false;
        if (!context.writer.append(",\"chord_extensions\":") ||
            !context.writer.u64(event.chord_extensions) ||
            !context.writer.append(",\"chord_quality\":") ||
            !context.writer.quoted(detail::chord_quality_name(event.chord_quality)) ||
            !context.writer.append(",\"chord_root\":") || !context.writer.u64(event.chord_root) ||
            !context.writer.append(",\"position\":") ||
            !context.writer.i64(event.position.value, true) ||
            !context.writer.append(",\"scale_mode\":") ||
            !context.writer.quoted(detail::scale_mode_name(event.scale_mode)) ||
            !context.writer.append(",\"scale_root\":") || !context.writer.u64(event.scale_root) ||
            !context.writer.append(",\"voicing\":"))
            return false;
        // The model validated the voicing, so an empty name here would mean a
        // value outside the enum reached the writer. Fail rather than emit an
        // empty string the decoder would reject on the way back in.
        if (event.voicing) {
            const auto name = detail::chord_voicing_name(*event.voicing);
            if (name.empty() || !context.writer.quoted(name))
                return false;
        } else if (!context.writer.append("null")) {
            return false;
        }
        if (!context.writer.character('}'))
            return false;
    }
    return context.writer.character(']');
}

bool write_dynamics_lane(EncodeContext& context, const DynamicsLane& lane) {
    if (!context.writer.character('['))
        return false;
    for (std::size_t index = 0; index < lane.events().size(); ++index) {
        const auto& event = lane.events()[index];
        // The intensity is written as its IEEE bit pattern, the same spelling
        // an automation point uses for its value, so a reload reproduces the
        // authored float exactly rather than the nearest decimal.
        if ((index != 0 && !context.writer.character(',')) ||
            !context.writer.append("{\"intensity_bits\":") ||
            !context.writer.u64(std::bit_cast<std::uint32_t>(event.intensity), true) ||
            !context.writer.append(",\"interpolation\":") ||
            !context.writer.quoted(
                event.interpolation == AutomationInterpolation::Hold ? "hold" : "continuous") ||
            !context.writer.append(",\"position\":") ||
            !context.writer.i64(event.position.value, true) || !context.writer.character('}'))
            return false;
    }
    return context.writer.character(']');
}

bool write_marker(EncodeContext& context, const SequenceMarker& marker) {
    return write_envelope(context, "pulp.timeline.marker", 1, [&] {
        if (!context.writer.character('{'))
            return false;
        if (marker.color && (!context.writer.append("\"color\":") ||
                             !context.writer.u64(*marker.color) || !context.writer.character(',')))
            return false;
        return context.writer.append("\"id\":") && context.writer.u64(marker.id.value, true) &&
               context.writer.append(",\"name\":") && context.writer.quoted(marker.name) &&
               context.writer.append(",\"position\":") &&
               context.writer.i64(marker.position.value, true) && context.writer.character('}');
    });
}

bool write_region(EncodeContext& context, const SequenceRegion& region) {
    return write_envelope(context, "pulp.timeline.region", 1, [&] {
        if (!context.writer.character('{'))
            return false;
        if (region.color && (!context.writer.append("\"color\":") ||
                             !context.writer.u64(*region.color) || !context.writer.character(',')))
            return false;
        const auto role = detail::section_role_name(region.role);
        if (role.empty())
            return false;
        return context.writer.append("\"duration\":") &&
               context.writer.i64(region.duration.value, true) &&
               context.writer.append(",\"id\":") && context.writer.u64(region.id.value, true) &&
               context.writer.append(",\"name\":") && context.writer.quoted(region.name) &&
               context.writer.append(",\"position\":") &&
               context.writer.i64(region.position.value, true) &&
               context.writer.append(",\"role\":") && context.writer.quoted(role) &&
               context.writer.character('}');
    });
}

bool write_groove(EncodeContext& context, const GrooveTemplate& groove) {
    if (!context.writer.append("{\"name\":") || !context.writer.quoted(groove.name()) ||
        !context.writer.append(",\"step\":") || !context.writer.i64(groove.step().value, true) ||
        !context.writer.append(",\"steps\":["))
        return false;
    for (std::size_t index = 0; index < groove.steps().size(); ++index) {
        const auto& step = groove.steps()[index];
        if ((index != 0 && !context.writer.character(',')) ||
            !context.writer.append("{\"timing_offset\":") ||
            !context.writer.i64(step.timing_offset.value, true) ||
            !context.writer.append(",\"velocity_scale\":") ||
            !context.writer.u64(static_cast<std::uint64_t>(step.velocity_scale)) ||
            !context.writer.character('}'))
            return false;
    }
    return context.writer.append("],\"swing_denominator\":") &&
           context.writer.i64(groove.swing().denominator, true) &&
           context.writer.append(",\"swing_grid\":") &&
           context.writer.i64(groove.swing_grid().value, true) &&
           context.writer.append(",\"swing_numerator\":") &&
           context.writer.i64(groove.swing().numerator, true) &&
           context.writer.append(",\"timing_strength\":") &&
           context.writer.u64(static_cast<std::uint64_t>(groove.timing_strength())) &&
           context.writer.append(",\"velocity_strength\":") &&
           context.writer.u64(static_cast<std::uint64_t>(groove.velocity_strength())) &&
           context.writer.character('}');
}

const char* follow_action_kind_name(FollowActionKind kind) noexcept {
    switch (kind) {
    case FollowActionKind::None:
        return "none";
    case FollowActionKind::Stop:
        return "stop";
    case FollowActionKind::Again:
        return "again";
    case FollowActionKind::Previous:
        return "previous";
    case FollowActionKind::Next:
        return "next";
    case FollowActionKind::First:
        return "first";
    case FollowActionKind::Last:
        return "last";
    case FollowActionKind::Any:
        return "any";
    case FollowActionKind::Other:
        return "other";
    case FollowActionKind::Jump:
        return "jump";
    }
    return "none";
}

bool write_slot(EncodeContext& context, const Slot& slot) {
    return write_envelope(context, "pulp.timeline.slot", 1, [&] {
        if (!context.writer.append("{\"clip_id\":") ||
            !context.writer.u64(slot.clip_id.value, true) ||
            !context.writer.append(",\"follow\":{\"choices\":["))
            return false;
        const auto choices = slot.follow.active();
        for (std::size_t index = 0; index < choices.size(); ++index) {
            const auto& choice = choices[index];
            if ((index && !context.writer.character(',')) || !context.writer.append("{\"kind\":") ||
                !context.writer.quoted(follow_action_kind_name(choice.kind)) ||
                !context.writer.append(",\"target\":") ||
                !context.writer.u64(choice.target.value, true) ||
                !context.writer.append(",\"weight\":") || !context.writer.u64(choice.weight) ||
                !context.writer.character('}'))
                return false;
        }
        return context.writer.append("],\"grid\":") &&
               context.writer.i64(slot.follow.grid.value, true) &&
               context.writer.append(",\"repetitions\":") &&
               context.writer.u64(slot.follow.repetitions) && context.writer.append("},\"id\":") &&
               context.writer.u64(slot.id.value, true) &&
               context.writer.append(",\"launch_quantize\":{\"grid\":") &&
               context.writer.i64(slot.launch_quantize.grid.value, true) &&
               context.writer.append(",\"phase\":") &&
               context.writer.i64(slot.launch_quantize.phase.value, true) &&
               context.writer.append("}}");
    });
}

bool write_scene(EncodeContext& context, const Scene& scene) {
    return write_envelope(context, "pulp.timeline.scene", 1, [&] {
        if (!context.writer.append("{\"id\":") || !context.writer.u64(scene.id.value, true) ||
            !context.writer.append(",\"name\":") || !context.writer.quoted(scene.name) ||
            !context.writer.append(",\"slots\":["))
            return false;
        std::size_t index = 0;
        for (const auto& slot : scene.slots) {
            if ((index++ && !context.writer.character(',')) || !write_slot(context, slot))
                return false;
        }
        return context.writer.append("]}");
    });
}

bool write_sequence(EncodeContext& context, const Sequence& sequence) {
    return write_envelope(
        context, detail::sequence_schema_policy.type_name,
        detail::sequence_schema_policy.current_version, [&] {
            if (!context.writer.append("{\"absolute_duration\":"))
                return false;
            if (sequence.absolute_duration()) {
                if (!context.writer.append("{\"sample_count\":") ||
                    !context.writer.u64(sequence.absolute_duration()->sample_count, true) ||
                    !context.writer.append(",\"sample_rate\":") ||
                    !write_rate(context, sequence.absolute_duration()->sample_rate) ||
                    !context.writer.character('}'))
                    return false;
            } else if (!context.writer.append("null"))
                return false;
            if (!context.writer.append(",\"chord_scale_lane\":") ||
                !write_chord_scale_lane(context, sequence.chord_scale_lane()) ||
                !context.writer.append(",\"dynamics_lane\":") ||
                !write_dynamics_lane(context, sequence.dynamics_lane()) ||
                !context.writer.append(",\"groove\":") || !write_groove(context, sequence.groove()))
                return false;
            if (!context.writer.append(",\"id\":") ||
                !context.writer.u64(sequence.id().value, true) ||
                !context.writer.append(",\"markers\":["))
                return false;
            for (std::size_t index = 0; index < sequence.markers().size(); ++index)
                if ((index != 0 && !context.writer.character(',')) ||
                    !write_marker(context, sequence.markers()[index]))
                    return false;
            if (!context.writer.append("],\"musical_duration\":"))
                return false;
            if (sequence.duration()) {
                if (!context.writer.i64(sequence.duration()->value, true))
                    return false;
            } else if (!context.writer.append("null"))
                return false;
            if (!context.writer.append(",\"name\":") || !context.writer.quoted(sequence.name()) ||
                !context.writer.append(",\"regions\":["))
                return false;
            for (std::size_t index = 0; index < sequence.regions().size(); ++index)
                if ((index != 0 && !context.writer.character(',')) ||
                    !write_region(context, sequence.regions()[index]))
                    return false;
            if (!context.writer.append("],\"scenes\":["))
                return false;
            std::size_t scene_index = 0;
            for (const auto& scene : sequence.scenes()) {
                if ((scene_index++ && !context.writer.character(',')) ||
                    !write_scene(context, scene))
                    return false;
            }
            if (!context.writer.append("],\"track_order\":["))
                return false;
            for (std::size_t index = 0; index < sequence.track_order().size(); ++index)
                if ((index != 0 && !context.writer.character(',')) ||
                    !context.writer.u64(sequence.track_order()[index].value, true))
                    return false;
            if (!context.writer.append("],\"tracks\":["))
                return false;
            for (std::size_t index = 0; index < sequence.tracks().size(); ++index)
                if ((index != 0 && !context.writer.character(',')) ||
                    !write_track(context, sequence.tracks()[index]))
                    return false;
            return context.writer.append("]}");
        });
}

} // namespace

runtime::Result<SerializedSnapshot, PersistenceError>
serialize_project(const Project& project, const SchemaRegistry& registry,
                  const SerializeOptions& options) {
    if (const auto invalid = detail::validate_structural_registry(registry))
        return fail<SerializedSnapshot>(*invalid, "/");
    if (!is_valid_utf8(project.name()))
        return fail<SerializedSnapshot>(PersistenceErrorCode::InvalidUtf8, "/data/name");
    for (std::size_t asset_index = 0; asset_index < project.assets().size(); ++asset_index) {
        const auto& asset = project.assets()[asset_index];
        const auto asset_path = "/data/assets/" + std::to_string(asset_index) + "/data";
        if (!is_valid_utf8(asset.name))
            return fail<SerializedSnapshot>(PersistenceErrorCode::InvalidUtf8,
                                            asset_path + "/name");
        for (std::size_t index = 0; index < asset.locators.size(); ++index)
            if (!is_valid_utf8(asset.locators[index].hint))
                return fail<SerializedSnapshot>(PersistenceErrorCode::InvalidUtf8,
                                                asset_path + "/locators/" + std::to_string(index) +
                                                    "/hint");
        for (std::size_t representation_index = 0;
             representation_index < asset.representations.size(); ++representation_index) {
            const auto& representation = asset.representations[representation_index];
            const auto representation_path =
                asset_path + "/representations/" + std::to_string(representation_index) + "/data";
            if (!is_valid_utf8(representation.role))
                return fail<SerializedSnapshot>(PersistenceErrorCode::InvalidUtf8,
                                                representation_path + "/role");
            for (std::size_t index = 0; index < representation.locators.size(); ++index)
                if (!is_valid_utf8(representation.locators[index].hint))
                    return fail<SerializedSnapshot>(PersistenceErrorCode::InvalidUtf8,
                                                    representation_path + "/locators/" +
                                                        std::to_string(index) + "/hint");
        }
    }
    for (std::size_t sequence_index = 0; sequence_index < project.sequences().size();
         ++sequence_index) {
        const auto& sequence = project.sequences()[sequence_index];
        const auto sequence_path = "/data/sequences/" + std::to_string(sequence_index) + "/data";
        if (!is_valid_utf8(sequence.name()))
            return fail<SerializedSnapshot>(PersistenceErrorCode::InvalidUtf8,
                                            sequence_path + "/name");
        if (!is_valid_utf8(sequence.groove().name()))
            return fail<SerializedSnapshot>(PersistenceErrorCode::InvalidUtf8,
                                            sequence_path + "/groove/name");
        for (std::size_t index = 0; index < sequence.markers().size(); ++index)
            if (!is_valid_utf8(sequence.markers()[index].name))
                return fail<SerializedSnapshot>(PersistenceErrorCode::InvalidUtf8,
                                                sequence_path + "/markers/" +
                                                    std::to_string(index) + "/data/name");
        for (std::size_t index = 0; index < sequence.regions().size(); ++index)
            if (!is_valid_utf8(sequence.regions()[index].name))
                return fail<SerializedSnapshot>(PersistenceErrorCode::InvalidUtf8,
                                                sequence_path + "/regions/" +
                                                    std::to_string(index) + "/data/name");
        std::size_t scene_index = 0;
        for (const auto& scene : sequence.scenes()) {
            if (!is_valid_utf8(scene.name))
                return fail<SerializedSnapshot>(PersistenceErrorCode::InvalidUtf8,
                                                sequence_path + "/scenes/" +
                                                    std::to_string(scene_index) + "/data/name");
            ++scene_index;
        }
        for (std::size_t track_index = 0; track_index < sequence.tracks().size(); ++track_index) {
            const auto& track = sequence.tracks()[track_index];
            const auto track_path =
                sequence_path + "/tracks/" + std::to_string(track_index) + "/data";
            if (!is_valid_utf8(track.name()))
                return fail<SerializedSnapshot>(PersistenceErrorCode::InvalidUtf8,
                                                track_path + "/name");
            for (std::size_t device_index = 0; device_index < track.device_chain().size();
                 ++device_index)
                if (!is_valid_utf8(
                        track.device_chain()[device_index].configuration.binding_key))
                    return fail<SerializedSnapshot>(
                        PersistenceErrorCode::InvalidUtf8,
                        track_path + "/device_chain/" + std::to_string(device_index) +
                            "/data/binding_key");
            for (std::size_t lane_index = 0; lane_index < track.take_lanes().size(); ++lane_index)
                if (!is_valid_utf8(track.take_lanes()[lane_index].name()))
                    return fail<SerializedSnapshot>(PersistenceErrorCode::InvalidUtf8,
                                                    track_path + "/take_lanes/" +
                                                        std::to_string(lane_index) + "/data/name");
        }
    }
    EncodeContext context{JsonWriter(options.max_output_bytes), registry, false, std::nullopt};
    const auto wrote = write_envelope(
        context, detail::project_schema_policy.type_name,
        detail::project_schema_policy.current_version, [&] {
            if (!context.writer.append("{\"assets\":["))
                return false;
            for (std::size_t index = 0; index < project.assets().size(); ++index)
                if ((index != 0 && !context.writer.character(',')) ||
                    !write_asset(context, project.assets()[index]))
                    return false;
            if (!context.writer.append("],\"id\":") ||
                !context.writer.u64(project.id().value, true) ||
                !context.writer.append(",\"identities\":["))
                return false;
            const auto identities = detail::ProjectStateAccess::identity_entries(project);
            for (std::size_t index = 0; index < identities.size(); ++index) {
                const auto& identity = identities[index];
                const auto& location = identity.location;
                if ((index != 0 && !context.writer.character(',')) ||
                    !context.writer.append("{\"active\":") ||
                    !context.writer.append(location.active ? "true" : "false") ||
                    !context.writer.append(",\"clip_id\":") ||
                    !context.writer.u64(location.clip_id.value, true) ||
                    !context.writer.append(",\"id\":") ||
                    !context.writer.u64(identity.item.value, true) ||
                    !context.writer.append(",\"kind\":") ||
                    !context.writer.quoted(item_kind_name(location.kind)) ||
                    !context.writer.append(",\"parent_id\":") ||
                    !context.writer.u64(location.parent_id.value, true) ||
                    !context.writer.append(",\"sequence_id\":") ||
                    !context.writer.u64(location.sequence_id.value, true) ||
                    !context.writer.append(",\"track_id\":") ||
                    !context.writer.u64(location.track_id.value, true) ||
                    !context.writer.character('}'))
                    return false;
            }
            if (!context.writer.append("],\"meter_map\":") ||
                !write_meter_map(context, project.meter_map()) ||
                !context.writer.append(",\"name\":") || !context.writer.quoted(project.name()) ||
                !context.writer.append(",\"next_item_id\":") ||
                !context.writer.u64(project.next_item_id(), true) ||
                !context.writer.append(",\"root_sequence_id\":") ||
                !context.writer.u64(project.root_sequence_id().value, true) ||
                !context.writer.append(",\"sequences\":["))
                return false;
            for (std::size_t index = 0; index < project.sequences().size(); ++index)
                if ((index != 0 && !context.writer.character(',')) ||
                    !write_sequence(context, project.sequences()[index]))
                    return false;
            if (!context.writer.character(']'))
                return false;
            if (project.session_start() &&
                (!context.writer.append(",\"session_start\":{\"sample_rate\":") ||
                 !write_rate(context, project.session_start()->sample_rate) ||
                 !context.writer.append(",\"start\":") ||
                 !context.writer.i64(project.session_start()->start.value, true) ||
                 !context.writer.character('}')))
                return false;
            if (!context.writer.append(",\"tempo_map\":") ||
                !write_tempo_map(context, project.tempo_map()))
                return false;
            if (project.tuning() && (!context.writer.append(",\"tuning\":") ||
                                     !write_tuning(context, *project.tuning())))
                return false;
            return context.writer.character('}');
        });
    if (!wrote) {
        if (context.failure)
            return runtime::Result<SerializedSnapshot, PersistenceError>(
                runtime::Err(std::move(*context.failure)));
        return runtime::Result<SerializedSnapshot, PersistenceError>(
            runtime::Err(context.writer.error()));
    }
    auto json = context.writer.take();
    return runtime::Result<SerializedSnapshot, PersistenceError>(
        runtime::Ok(SerializedSnapshot{std::move(json), context.opaque}));
}

} // namespace pulp::timeline
