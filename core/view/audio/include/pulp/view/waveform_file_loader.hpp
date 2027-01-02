#pragma once

#include <pulp/audio/audio_reader.hpp>
#include <pulp/view/waveform_editor.hpp>

#include <cstdint>
#include <memory>
#include <string>

namespace pulp::view {

/// A bounded, UI-thread-driven audio file reader for WaveformEditor.
/// Call pump() once per idle turn; it caps the decoded frames per call.
/// The editor must outlive this loader. No worker mutates View state.
class WaveformFileLoader {
  public:
    explicit WaveformFileLoader(WaveformEditor& editor) : editor_(editor) {}

    /// Opens a seekable source without decoding the entire file. Returns false
    /// with a visible editor error for an unreadable or unsupported source.
    bool open(const std::string& path, uint32_t channel = 0);

    /// Decode at most max_frames into the editor, then yield to the caller.
    WaveformLoadState pump(uint32_t max_frames = 16384);
    void cancel();
    uint64_t frames_read() const {
        return frames_read_;
    }

  private:
    WaveformEditor& editor_;
    std::unique_ptr<audio::AudioReader> reader_;
    uint64_t frames_read_ = 0;
    uint64_t total_frames_ = 0;
    uint64_t generation_ = 0;
    uint32_t channel_ = 0;
};

} // namespace pulp::view
