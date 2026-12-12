#pragma once

#include <cstdint>
#include <string_view>

namespace pulp::timeline::detail {

struct TrackSchemaVersionPolicy {
    std::string_view type_name;
    std::uint32_t oldest_readable_version;
    std::uint32_t current_version;
    std::uint32_t device_chain_introduced_version;
    std::uint32_t automation_introduced_version;
    std::uint32_t takes_introduced_version;
    std::uint32_t active_take_lane_introduced_version;
    std::uint32_t freeze_introduced_version;
    std::uint32_t mixer_introduced_version;
    std::uint32_t tuning_introduced_version;
    std::uint32_t modulation_introduced_version;
    std::uint32_t mixer_flags_introduced_version;

    [[nodiscard]] constexpr bool requires_device_chain(std::uint32_t version) const noexcept {
        return version >= device_chain_introduced_version;
    }

    [[nodiscard]] constexpr bool requires_automation(std::uint32_t version) const noexcept {
        return version >= automation_introduced_version;
    }

    // Take lanes and record-arm entered the schema together at v4.
    [[nodiscard]] constexpr bool requires_takes(std::uint32_t version) const noexcept {
        return version >= takes_introduced_version;
    }

    [[nodiscard]] constexpr bool requires_active_take_lane(std::uint32_t version) const noexcept {
        return version >= active_take_lane_introduced_version;
    }

    [[nodiscard]] constexpr bool supports_freeze(std::uint32_t version) const noexcept {
        return version >= freeze_introduced_version;
    }

    [[nodiscard]] constexpr bool supports_mixer(std::uint32_t version) const noexcept {
        return version >= mixer_introduced_version;
    }

    // The tuning this track overrides the project's with, when it states one.
    [[nodiscard]] constexpr bool supports_tuning(std::uint32_t version) const noexcept {
        return version >= tuning_introduced_version;
    }

    // Modulators, macro controls, and modulation routes entered the schema
    // together at v9. All three are optional members whose absence is the empty
    // collection, so a track that authored none is byte-identical to its v8 form.
    [[nodiscard]] constexpr bool supports_modulation(std::uint32_t version) const noexcept {
        return version >= modulation_introduced_version;
    }
};

inline constexpr TrackSchemaVersionPolicy track_schema_policy{
    "pulp.timeline.track", 1, 10, 2, 3, 4, 5, 6, 7, 8, 9, 10,
};
static_assert(
    track_schema_policy.oldest_readable_version > 0 &&
    track_schema_policy.oldest_readable_version <= track_schema_policy.current_version &&
    track_schema_policy.device_chain_introduced_version > 0 &&
    track_schema_policy.device_chain_introduced_version <= track_schema_policy.current_version &&
    !track_schema_policy.requires_device_chain(track_schema_policy.device_chain_introduced_version -
                                               1) &&
    track_schema_policy.requires_device_chain(
        track_schema_policy.device_chain_introduced_version) &&
    track_schema_policy.automation_introduced_version > 0 &&
    track_schema_policy.automation_introduced_version <= track_schema_policy.current_version &&
    !track_schema_policy.requires_automation(track_schema_policy.automation_introduced_version -
                                             1) &&
    track_schema_policy.requires_automation(track_schema_policy.automation_introduced_version) &&
    track_schema_policy.takes_introduced_version > 0 &&
    track_schema_policy.takes_introduced_version <= track_schema_policy.current_version &&
    !track_schema_policy.requires_takes(track_schema_policy.takes_introduced_version - 1) &&
    track_schema_policy.requires_takes(track_schema_policy.takes_introduced_version) &&
    track_schema_policy.active_take_lane_introduced_version > 0 &&
    track_schema_policy.active_take_lane_introduced_version <=
        track_schema_policy.current_version &&
    !track_schema_policy.requires_active_take_lane(
        track_schema_policy.active_take_lane_introduced_version - 1) &&
    track_schema_policy.requires_active_take_lane(
        track_schema_policy.active_take_lane_introduced_version) &&
    track_schema_policy.freeze_introduced_version > 0 &&
    track_schema_policy.freeze_introduced_version <= track_schema_policy.current_version &&
    !track_schema_policy.supports_freeze(track_schema_policy.freeze_introduced_version - 1) &&
    track_schema_policy.supports_freeze(track_schema_policy.freeze_introduced_version) &&
    track_schema_policy.mixer_introduced_version > 0 &&
    track_schema_policy.mixer_introduced_version <= track_schema_policy.current_version &&
    !track_schema_policy.supports_mixer(track_schema_policy.mixer_introduced_version - 1) &&
    track_schema_policy.supports_mixer(track_schema_policy.mixer_introduced_version) &&
    track_schema_policy.tuning_introduced_version > track_schema_policy.mixer_introduced_version &&
    track_schema_policy.tuning_introduced_version <= track_schema_policy.current_version &&
    !track_schema_policy.supports_tuning(track_schema_policy.tuning_introduced_version - 1) &&
    track_schema_policy.supports_tuning(track_schema_policy.tuning_introduced_version) &&
    track_schema_policy.modulation_introduced_version >
        track_schema_policy.tuning_introduced_version &&
    track_schema_policy.modulation_introduced_version <= track_schema_policy.current_version &&
    !track_schema_policy.supports_modulation(track_schema_policy.modulation_introduced_version -
                                             1) &&
    track_schema_policy.supports_modulation(track_schema_policy.modulation_introduced_version));

} // namespace pulp::timeline::detail
