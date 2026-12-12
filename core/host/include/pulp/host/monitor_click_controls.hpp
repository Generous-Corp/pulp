#pragma once

#include <pulp/playback/metronome.hpp>
#include <pulp/state/store.hpp>

#include <array>
#include <cstdint>
#include <optional>

namespace pulp::host {

struct MonitorClickSettings {
    bool enabled = false;
    playback::ClickMonitorRoute route;
    std::uint32_t count_in_bars = 0;

    /// The stable parameter range covers up to 64 channels. A session must
    /// validate the selected route against its prepared output before use.
    bool has_output_channel(std::uint32_t channels) const noexcept {
        return route.output_channel < channels;
    }
};

/// Registers automatable controls in the host's store. The store owns the
/// parameter values and must outlive the controls. Read once per callback;
/// latch count-in bars when starting a transport command.
class MonitorClickControls {
  public:
    static constexpr state::ParamID kEnabled = 0x636c6b65;
    static constexpr state::ParamID kBeatLevel = 0x636c6b6c;
    static constexpr state::ParamID kAccentLevel = 0x636c6b61;
    static constexpr state::ParamID kOutputChannel = 0x636c6b63;
    static constexpr state::ParamID kCountInBars = 0x636c6b62;

    static std::optional<MonitorClickControls> register_in(state::StateStore& store) {
        const std::array parameters{
            state::ParamInfo{.id = kEnabled,
                             .name = "Click Enabled",
                             .range = {0, 1, 0, 1},
                             .kind = state::ParamKind::Toggle},
            state::ParamInfo{.id = kBeatLevel, .name = "Click Level", .range = {0, 1, 0.25f}},
            state::ParamInfo{
                .id = kAccentLevel, .name = "Click Accent Level", .range = {0, 1, 0.5f}},
            state::ParamInfo{.id = kOutputChannel,
                             .name = "Click Output Channel",
                             .range = {0, 63, 0, 1},
                             .kind = state::ParamKind::Integer},
            state::ParamInfo{.id = kCountInBars,
                             .name = "Count-in Bars",
                             .range = {0, 16, 0, 1},
                             .kind = state::ParamKind::Integer},
        };

        // Registration is on the control thread. Check all IDs before writing
        // so a collision cannot leave part of this control set installed.
        for (const auto& parameter : parameters)
            if (store.info(parameter.id) != nullptr)
                return std::nullopt;
        for (const auto& parameter : parameters)
            if (!store.add_parameter(parameter))
                return std::nullopt;

        return MonitorClickControls{store.param_reader(kEnabled), store.param_reader(kBeatLevel),
                                    store.param_reader(kAccentLevel),
                                    store.param_reader(kOutputChannel),
                                    store.param_reader(kCountInBars)};
    }

    MonitorClickSettings read() const noexcept {
        return {
            .enabled = enabled_.get() >= 0.5f,
            .route = {.output_channel = static_cast<std::uint32_t>(output_channel_.get()),
                      .beat_level = beat_level_.get(),
                      .accent_level = accent_level_.get()},
            .count_in_bars = static_cast<std::uint32_t>(count_in_bars_.get()),
        };
    }

  private:
    MonitorClickControls(state::ParamReader enabled, state::ParamReader level,
                         state::ParamReader accent, state::ParamReader output,
                         state::ParamReader bars) noexcept
        : enabled_(enabled), beat_level_(level), accent_level_(accent), output_channel_(output),
          count_in_bars_(bars) {}

    state::ParamReader enabled_;
    state::ParamReader beat_level_;
    state::ParamReader accent_level_;
    state::ParamReader output_channel_;
    state::ParamReader count_in_bars_;
};

} // namespace pulp::host
