#include <pulp/view/waveform_file_loader.hpp>

#include <algorithm>
#include <limits>

namespace pulp::view {

bool WaveformFileLoader::open(const std::string& path, uint32_t channel) {
    auto reader = audio::AudioReader::open_file(path, {}, audio::AudioReaderFallback::Refuse);
    if (!reader) {
        editor_.show_load_error("Unable to read audio file");
        return false;
    }
    const auto& info = reader->info();
    if (info.num_frames == 0 ||
        info.num_frames > static_cast<uint64_t>(std::numeric_limits<int>::max()) ||
        info.sample_rate == 0 || channel >= info.num_channels) {
        editor_.show_load_error("Audio file has no usable channel or is too long");
        return false;
    }

    reader_.reset();
    frames_read_ = 0;
    total_frames_ = info.num_frames;
    channel_ = channel;
    editor_.begin_loading(static_cast<int>(total_frames_), static_cast<float>(info.sample_rate));
    generation_ = editor_.load_generation();
    reader_ = std::move(reader);
    return true;
}

WaveformLoadState WaveformFileLoader::pump(uint32_t max_frames) {
    if (generation_ != editor_.load_generation()) {
        reader_.reset();
        return editor_.load_state();
    }
    if (!reader_ || editor_.load_state() != WaveformLoadState::loading || max_frames == 0)
        return editor_.load_state();

    const auto count = std::min<uint64_t>({max_frames, 16384u, total_frames_ - frames_read_});
    auto chunk = reader_->read(frames_read_, count);
    if (!chunk || chunk->empty() || channel_ >= chunk->channels.size() ||
        chunk->num_frames() != count) {
        reader_.reset();
        editor_.fail_loading("Audio file could not be read completely");
        return editor_.load_state();
    }

    editor_.append_loading_samples(chunk->channels[channel_].data(), static_cast<int>(count));
    frames_read_ += count;
    if (frames_read_ == total_frames_) {
        reader_.reset();
        editor_.finish_loading();
    }
    return editor_.load_state();
}

void WaveformFileLoader::cancel() {
    reader_.reset();
    if (generation_ == editor_.load_generation())
        editor_.cancel_loading();
}

} // namespace pulp::view
