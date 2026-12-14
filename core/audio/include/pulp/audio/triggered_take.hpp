#pragma once

#include <cstdint>
#include <limits>
#include <optional>

namespace pulp::audio {

struct TriggeredTakeConfig {
    std::uint64_t pre_roll_frames = 0;
    std::uint64_t quiet_frames = 0;
    std::uint64_t max_recorded_frames = 0;
};

enum class TriggeredTakeState { kIdle, kArmed, kRecording };
enum class TriggeredTakeEnd { kQuiet, kFrameLimit };

struct TriggeredTakeFrame {
    bool onset = false;
    bool quiet = false;
};

struct TriggeredTakeResult {
    std::uint64_t pre_roll_frames;
    std::uint64_t recorded_frames;
    TriggeredTakeEnd end;

    [[nodiscard]] constexpr std::uint64_t frame_count() const noexcept {
        return pre_roll_frames + recorded_frames;
    }
};

/// Selects a take ending at the current frame from a caller-owned rolling
/// history. The owner classifies samples and advances the tracker once per
/// input frame, in capture order, on the same thread as that history.
class TriggeredTake {
  public:
    /// Use available_history for frames already retained before arming.
    /// The history must retain at least pre-roll plus the maximum take.
    [[nodiscard]] constexpr bool arm(TriggeredTakeConfig config,
                                     std::uint64_t available_history = 0) noexcept {
        if (state_ != TriggeredTakeState::kIdle || config.quiet_frames == 0 ||
            config.max_recorded_frames == 0 ||
            config.pre_roll_frames >
                std::numeric_limits<std::uint64_t>::max() - config.max_recorded_frames)
            return false;
        config_ = config;
        pre_roll_ =
            available_history < config.pre_roll_frames ? available_history : config.pre_roll_frames;
        state_ = TriggeredTakeState::kArmed;
        return true;
    }

    constexpr void cancel() noexcept {
        state_ = TriggeredTakeState::kIdle;
        recorded_ = 0;
        quiet_ = 0;
    }

    [[nodiscard]] constexpr TriggeredTakeState state() const noexcept {
        return state_;
    }

    /// The onset frame is the first recorded frame. Quiet counting starts
    /// after the onset and includes the final quiet frame in the result.
    /// On a tie the quiet result takes precedence. Completion disarms the
    /// tracker and the owner can snapshot the returned number of frames.
    [[nodiscard]] constexpr std::optional<TriggeredTakeResult>
    process_frame(TriggeredTakeFrame frame) noexcept {
        if (state_ == TriggeredTakeState::kIdle)
            return std::nullopt;
        if (state_ == TriggeredTakeState::kArmed) {
            if (!frame.onset) {
                if (pre_roll_ < config_.pre_roll_frames)
                    ++pre_roll_;
                return std::nullopt;
            }
            state_ = TriggeredTakeState::kRecording;
            recorded_ = 1;
        } else {
            ++recorded_;
            quiet_ = frame.quiet ? quiet_ + 1 : 0;
            if (quiet_ == config_.quiet_frames)
                return finish(TriggeredTakeEnd::kQuiet);
        }

        if (recorded_ == config_.max_recorded_frames)
            return finish(TriggeredTakeEnd::kFrameLimit);
        return std::nullopt;
    }

  private:
    constexpr TriggeredTakeResult finish(TriggeredTakeEnd end) noexcept {
        const TriggeredTakeResult result{pre_roll_, recorded_, end};
        cancel();
        return result;
    }

    TriggeredTakeConfig config_{};
    TriggeredTakeState state_ = TriggeredTakeState::kIdle;
    std::uint64_t pre_roll_ = 0;
    std::uint64_t recorded_ = 0;
    std::uint64_t quiet_ = 0;
};

} // namespace pulp::audio
