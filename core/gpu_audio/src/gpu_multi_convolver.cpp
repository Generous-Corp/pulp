#include <pulp/gpu_audio/gpu_multi_convolver.hpp>
#include <pulp/render/gpu_compute.hpp>

#include <pulp/gpu_audio/detail/gpu_ola.hpp>

#include "detail/gpu_compute_acquisition.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace pulp::gpu_audio {
namespace {
// Declared PDC in host blocks; shared by descriptor() and status_snapshot().
constexpr uint32_t kMultiConvolverLatencyBlocks = 2;
} // namespace

std::string GpuMultiConvolver::backend() const {
    return gpu_ ? gpu_->capabilities().backend : std::string();
}

GpuMultiConvolver::~GpuMultiConvolver() = default;

bool GpuMultiConvolver::device_lost() const noexcept {
    return gpu_ != nullptr && gpu_->device_lost();
}

GpuMultiConvolver::GpuMultiConvolver(uint32_t block_size, uint32_t sample_rate,
                                     std::vector<std::vector<float>> irs)
    : block_(block_size), sample_rate_(sample_rate), irs_(std::move(irs)),
      num_ir_(static_cast<uint32_t>(irs_.size())) {}

GpuAudioNodeDescriptor GpuMultiConvolver::descriptor() const {
    GpuAudioNodeDescriptor d;
    d.name = "gpu-multi-convolver";
    d.input_channels = 2;
    d.output_channels = 2;
    d.block_size = block_;
    d.sample_rate = sample_rate_;
    d.latency_blocks = kMultiConvolverLatencyBlocks;
    // The multi-room mode is the regime CPU cannot sustain at scale, so there is
    // no honest real-time CPU fallback: a (rare) miss outputs silence.
    d.miss_policy = MissPolicy::Silence;
    d.supports_cpu_fallback = false;
    return d;
}

bool GpuMultiConvolver::prepare() {
    // Release the old device and validate before creating a new one, so an
    // invalid configuration never spins up a device.
    prepared_ = false;
    unavailable_reason_ = GpuAudioUnavailableReason::NotPrepared;
    gpu_.reset();
    if (block_ == 0 || num_ir_ == 0)
        return false;
    if (std::all_of(irs_.begin(), irs_.end(), [](const auto& ir) { return ir.empty(); }))
        return false;
    auto acquired = detail::acquire_compute();
    if (!acquired.owned) {
        unavailable_reason_ = acquired.reason;
        return false;
    }
    return prepare_on(std::move(acquired.owned));
}

bool GpuMultiConvolver::prepare_on(std::unique_ptr<render::GpuCompute> gpu) {
    prepared_ = false;
    unavailable_reason_ = GpuAudioUnavailableReason::NotPrepared;
    gpu_.reset();
    // An injected device goes through the same acquisition as an owned one,
    // so a forced process refuses it; the node has no CPU fallback.
    if (!gpu)
        return false;
    if (const auto acquired = detail::acquire_compute(gpu.get()); acquired.device == nullptr) {
        unavailable_reason_ = acquired.reason;
        return false;
    }
    blocks_seen_.store(0, std::memory_order_relaxed);
    loss_block_.store(UINT64_MAX, std::memory_order_relaxed);
    if (block_ == 0 || num_ir_ == 0) return false;

    std::size_t max_ir = 0;
    for (const auto& ir : irs_) max_ir = std::max(max_ir, ir.size());
    if (max_ir == 0) return false;

    // fft_size = next power of two >= block + longest IR (linear convolution via
    // overlap-add; no time aliasing).
    fft_size_ = 1;
    while (fft_size_ < block_ + static_cast<uint32_t>(max_ir)) fft_size_ <<= 1;

    const uint32_t cplx = fft_size_ * 2u;
    in_pad_.assign(cplx, 0.0f);
    out_lr_.assign(cplx, 0.0f);              // L block [0,fft) + R block [fft,2fft)
    carry_l_.assign(fft_size_, 0.0f);
    carry_r_.assign(fft_size_, 0.0f);

    // Constant-power pan, normalized so the DECORRELATED room aggregate is
    // unity-RMS PER CHANNEL — i.e. a unity-RMS mono drive comes out unity-RMS on
    // each output channel, level-matching the single-IR path (and so the CPU
    // per-channel engine) on a mono/correlated drive. The rooms are phase-
    // decorrelated, so each output channel's power is the incoherent sum
    //   E[out_L^2] = (sum_k cos^2 theta_k) * pan_norm^2 * E[drive^2].
    // The azimuths spread evenly on [0, pi/2], so by the symmetry
    // theta_{N-1-k} = pi/2 - theta_k we have sum cos^2 = sum sin^2 = N/2 exactly.
    // Setting pan_norm = sqrt(2/N) therefore makes (sum cos^2) * pan_norm^2 = 1,
    // i.e. unity per-channel aggregate. The earlier 1/sqrt(N) left the aggregate
    // at sqrt(1/2) (~-3 dB), which is exactly the "GPU is quieter than CPU" jump
    // the user heard when toggling Engine with the default 16-room field. This is
    // +3 dB vs 1/sqrt(N); constant power (pan_l^2 + pan_r^2 == pan_norm^2) still
    // holds every instant, so Flow's moving field never pumps. Peak headroom is
    // preserved by the IRs' 0 dB peak-response normalization (see
    // normalize_peak_response): a full-scale tone still cannot clip because no
    // single room exceeds unity and the decorrelated rooms do not sum coherently.
    // A decorrelated stereo drive is still ~3 dB lower than the CPU per-channel
    // engine — that is the standard behavior of a mono reverb send (0.5*(L+R)
    // folds decorrelated content by 3 dB), not a bug the pan gain should mask.
    pan_l_.assign(num_ir_, 0.0f);
    pan_r_.assign(num_ir_, 0.0f);
    base_theta_.assign(num_ir_, 0.0f);
    pan_l_live_.assign(num_ir_, 0.0f);
    pan_r_live_.assign(num_ir_, 0.0f);
    pan_norm_ = std::sqrt(2.0f / static_cast<float>(num_ir_));
    block_counter_ = 0;
    for (uint32_t k = 0; k < num_ir_; ++k) {
        const float theta = flow_base_azimuth(k, num_ir_);  // 0..pi/2, even spread
        base_theta_[k] = theta;
        pan_l_[k] = std::cos(theta) * pan_norm_;
        pan_r_[k] = std::sin(theta) * pan_norm_;
    }

    gpu_ = std::move(gpu);
    unavailable_reason_ = GpuAudioUnavailableReason::DeviceInitFailed;

    // Build the num_ir IR spectra: zero-pad each IR to fft_size, forward-FFT on
    // the GPU, pack contiguously. Done once at prepare (non-RT).
    std::vector<float> ir_specs(static_cast<std::size_t>(cplx) * num_ir_, 0.0f);
    std::vector<float> pad(cplx, 0.0f);
    std::vector<float> spec(cplx, 0.0f);
    for (uint32_t k = 0; k < num_ir_; ++k) {
        std::fill(pad.begin(), pad.end(), 0.0f);
        const auto& ir = irs_[k];
        for (std::size_t i = 0; i < ir.size() && i < fft_size_; ++i)
            pad[2u * i] = ir[i];  // real; imag stays 0
        if (!gpu_->fft_forward(pad.data(), spec.data(), fft_size_)) {
            gpu_.reset();
            return false;
        }
        std::copy(spec.begin(), spec.end(),
                  ir_specs.begin() + static_cast<std::size_t>(k) * cplx);
    }

    if (!gpu_->prepare_multi_convolution(fft_size_, ir_specs.data(), num_ir_)) {
        gpu_.reset();
        return false;
    }

    prepared_ = true;
    unavailable_reason_ = GpuAudioUnavailableReason::None;
    return true;
}

bool GpuMultiConvolver::convolve_stereo(const float* mono_in, float* out_l,
                                        float* out_r, uint32_t n) {
    if (!prepared_ || !gpu_ || n != block_) return false;
    const std::uint64_t block = blocks_seen_.fetch_add(1, std::memory_order_relaxed);
    // A lost device cannot produce this block, and its readback would only
    // fail after a wait. Refuse up front; the caller applies the miss policy.
    // The first block found lost is the recovery sequence status reports.
    if (gpu_->device_lost()) {
        std::uint64_t none = UINT64_MAX;
        (void)loss_block_.compare_exchange_strong(none, block, std::memory_order_release,
                                                  std::memory_order_relaxed);
        return false;
    }

    // Zero-padded complex input (one shared block for all rooms).
    std::fill(in_pad_.begin(), in_pad_.end(), 0.0f);
    for (uint32_t i = 0; i < n; ++i) in_pad_[2u * i] = mono_in[i];

    // Flow: at depth 0 use the static prepared pans verbatim (bit-identical to
    // before); above 0 drift each room's pan this block. block_counter_ advances
    // on this (transport-worker) thread, so it owns the modulation phase.
    const float depth = flow_depth_.load(std::memory_order_relaxed);
    const float* pl = pan_l_.data();
    const float* pr = pan_r_.data();
    if (depth > 0.0f && num_ir_ > 0 && sample_rate_ > 0) {
        const double t = static_cast<double>(block_counter_) *
                         static_cast<double>(block_) / sample_rate_;
        flow_pans_from_base(base_theta_.data(), num_ir_, depth,
                            flow_spread_.load(std::memory_order_relaxed), t,
                            pan_norm_, pan_l_live_.data(), pan_r_live_.data());
        pl = pan_l_live_.data();
        pr = pan_r_live_.data();
    }
    ++block_counter_;

    if (!gpu_->multi_convolve(in_pad_.data(), pl, pr,
                              out_lr_.data(), fft_size_, num_ir_)) {
        return false;
    }

    // Overlap-add per channel: out_lr_ holds the full-length (fft_size) panned
    // L and R results (packed real, stride 1); add into the carry, emit the first
    // n, shift the carry. The guarded add resets a channel's carry and emits
    // silence on a non-finite readback rather than poisoning it for the session.
    const float* res_l = out_lr_.data();              // [0, fft_size)
    const float* res_r = out_lr_.data() + fft_size_;  // [fft_size, 2*fft_size)
    detail::overlap_add_block(carry_l_.data(), res_l, /*src_stride=*/1, out_l, fft_size_, n);
    detail::overlap_add_block(carry_r_.data(), res_r, /*src_stride=*/1, out_r, fft_size_, n);
    return true;
}

void GpuMultiConvolver::process_block(const audio::BufferView<const float>& input,
                                      audio::BufferView<float>& output, uint32_t n) {
    if (!prepared_ || !gpu_ || n != block_ || output.num_channels() < 2) {
        output.clear();
        return;
    }
    // Downmix the stereo input to one mono drive signal for the room bank.
    static thread_local std::vector<float> mono;
    mono.assign(n, 0.0f);
    const uint32_t in_ch = static_cast<uint32_t>(input.num_channels());
    if (in_ch >= 2) {
        const float* l = input.channel_ptr(0);
        const float* r = input.channel_ptr(1);
        for (uint32_t i = 0; i < n; ++i) mono[i] = 0.5f * (l[i] + r[i]);
    } else if (in_ch == 1) {
        const float* l = input.channel_ptr(0);
        for (uint32_t i = 0; i < n; ++i) mono[i] = l[i];
    }
    if (!convolve_stereo(mono.data(), output.channel_ptr(0), output.channel_ptr(1), n))
        output.clear();
}

GpuAudioStatus GpuMultiConvolver::status_snapshot() const noexcept {
    GpuAudioStatus status;
    if (!prepared_) {
        status.provider_state = GpuAudioProviderState::Uninitialized;
        return status;
    }
    status.requested_engine = GpuAudioEngine::Gpu;
    status.selected_engine = GpuAudioEngine::Unknown;
    status.provider = GpuAudioProvider::Unknown;
    status.fallback_policy = MissPolicy::Silence;
    status.fallback_available = false;
    status.diagnostics_available = true;
    status.sample_rate = sample_rate_;
    status.block_size = block_;
    status.latency_samples = kMultiConvolverLatencyBlocks * block_;
    status.recovery_reason = gpu_ != nullptr && gpu_->device_lost()
                                 ? GpuAudioRecoveryReason::ProviderLost
                                 : GpuAudioRecoveryReason::None;
    // The block at which the worker first found the device lost, or the next
    // block it will run for a loss it has not reached yet.
    if (status.recovery_reason != GpuAudioRecoveryReason::None) {
        const auto loss = loss_block_.load(std::memory_order_acquire);
        status.recovery_sequence =
            loss != UINT64_MAX ? loss : blocks_seen_.load(std::memory_order_relaxed);
    }
    status.provider_state = status.recovery_reason == GpuAudioRecoveryReason::ProviderLost
                                ? GpuAudioProviderState::Unavailable
                                : GpuAudioProviderState::Degraded;
    return status;
}

GpuAudioRecoveryReason GpuMultiConvolver::recovery_reason() const noexcept {
    return status_snapshot().recovery_reason;
}

bool GpuMultiConvolver::fenced() const noexcept {
    const auto status = status_snapshot();
    return status.provider_state == GpuAudioProviderState::Uninitialized ||
           status.recovery_reason != GpuAudioRecoveryReason::None;
}

void GpuMultiConvolver::process_cpu_fallback(const audio::BufferView<const float>&,
                                             audio::BufferView<float>& output,
                                             uint32_t) noexcept {
    // No real-time CPU fallback for the multi-room mode by design — output
    // silence on a miss rather than a misleading partial result.
    output.clear();
}

namespace detail {
bool prepare_gpu_multi_convolver_with(GpuMultiConvolver& node,
                                      std::unique_ptr<render::GpuCompute> gpu) noexcept {
    try {
        return node.prepare_on(std::move(gpu));
    } catch (...) {
        return false;
    }
}
} // namespace detail

} // namespace pulp::gpu_audio
