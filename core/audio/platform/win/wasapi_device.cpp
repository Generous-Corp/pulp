#include "wasapi_device.hpp"
#include <pulp/runtime/log.hpp>

#include <combaseapi.h>
#include <atomic>
#include <cstring>
#include <limits>
#include <algorithm>

// REFERENCE_TIME units: 100-nanosecond intervals
static constexpr long long REFTIMES_PER_SEC = 10'000'000LL;

namespace pulp::audio::win {

namespace {

std::uint64_t next_wasapi_route_instance_token() noexcept {
    static std::atomic<std::uint64_t> next{1};
    auto current = next.load(std::memory_order_relaxed);
    while (current != std::numeric_limits<std::uint64_t>::max()) {
        if (next.compare_exchange_weak(
                current, current + 1, std::memory_order_relaxed)) {
            return current;
        }
    }
    return 0;
}

} // namespace

// ── WasapiDevice ─────────────────────────────────────────────────────────

WasapiDevice::WasapiDevice(IMMDevice* device, EDataFlow flow)
    : device_(device), flow_(flow)
{
    // Caller has already AddRef'd
}

WasapiDevice::~WasapiDevice() {
    stop();
    if (is_open_) close();
    if (device_) { device_->Release(); device_ = nullptr; }
}

bool WasapiDevice::open(const DeviceConfig& config) {
    audio_io_timing_.invalidate();
    route_invalidation_gate_.reset();
    config_ = config;

    // Activate the audio client
    HRESULT hr = device_->Activate(
        __uuidof(IAudioClient), CLSCTX_ALL,
        nullptr, reinterpret_cast<void**>(&audio_client_));
    if (FAILED(hr)) {
        runtime::log_error("WASAPI: could not activate audio client (0x{:08x})", static_cast<unsigned>(hr));
        return finish_failed_open_(hr);
    }

    // Get the mix format (what the device natively supports in shared mode)
    WAVEFORMATEX* mix_format = nullptr;
    hr = audio_client_->GetMixFormat(&mix_format);
    if (FAILED(hr)) {
        runtime::log_error("WASAPI: could not get mix format (0x{:08x})", static_cast<unsigned>(hr));
        return finish_failed_open_(hr);
    }

    // Use the device's native format in shared mode. Pick the channel
    // budget based on direction — capture uses input_channels, render
    // uses output_channels.
    const int requested_channels = (flow_ == eCapture)
        ? config_.input_channels
        : config_.output_channels;
    actual_channels_ = std::min(
        static_cast<int>(mix_format->nChannels),
        std::max(requested_channels, 1));
    // engine_channels_ is the WASAPI packet stride (mix-format channel
    // count negotiated in Initialize). Capture packets are interleaved
    // at this stride regardless of what the user asked for, so the
    // deinterleave loop must use it as the per-frame source step.
    engine_channels_ = static_cast<int>(mix_format->nChannels);
    config_.sample_rate = static_cast<double>(mix_format->nSamplesPerSec);

    // Calculate buffer duration from requested buffer size
    REFERENCE_TIME requested_duration =
        static_cast<REFERENCE_TIME>(
            static_cast<double>(config_.buffer_size) / config_.sample_rate * REFTIMES_PER_SEC);

    // Create events for buffer notification and stop signaling
    buffer_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);  // Manual reset
    if (!buffer_event_ || !stop_event_) {
        runtime::log_error("WASAPI: could not create events");
        CoTaskMemFree(mix_format);
        close();
        return false;
    }

    // Initialize: shared (system mixer) or exclusive (sole endpoint owner) per
    // DeviceConfig::share_mode. Both run event-driven at the mix format.
    if (config_.share_mode == ShareMode::exclusive) {
        hr = initialize_exclusive_(mix_format);
    } else {
        // Shared mode. When the caller opted into low latency, try the
        // IAudioClient3 engine-minimum-period path first (W4b); if it can't be
        // taken (no IAudioClient3, unsupported format/period, or the call
        // fails), honestly degrade to the standard shared Initialize below.
        bool low_latency_ok = false;
        if (config_.low_latency) {
            HRESULT ll_hr = initialize_shared_low_latency_(mix_format);
            if (SUCCEEDED(ll_hr)) {
                low_latency_ok = true;
                hr = ll_hr;
            } else {
                runtime::log_warn(
                    "WASAPI: shared low-latency (IAudioClient3) unavailable "
                    "(0x{:08x}); falling back to standard shared init",
                    static_cast<unsigned>(ll_hr));
            }
        }
        if (!low_latency_ok) {
            hr = audio_client_->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST,
                requested_duration,
                0,  // periodicity (must be 0 for shared mode)
                mix_format,
                nullptr);  // session GUID
        }
    }

    CoTaskMemFree(mix_format);

    if (FAILED(hr)) {
        runtime::log_error("WASAPI: could not initialize audio client ({} mode, 0x{:08x})",
                           config_.share_mode == ShareMode::exclusive ? "exclusive" : "shared",
                           static_cast<unsigned>(hr));
        return finish_failed_open_(hr);
    }

    // Set the event handle for buffer notifications
    hr = audio_client_->SetEventHandle(buffer_event_);
    if (FAILED(hr)) {
        runtime::log_error("WASAPI: could not set event handle (0x{:08x})", static_cast<unsigned>(hr));
        return finish_failed_open_(hr);
    }

    // Get the actual buffer size allocated by WASAPI
    hr = audio_client_->GetBufferSize(&buffer_frames_);
    if (FAILED(hr)) {
        runtime::log_error("WASAPI: could not get buffer size (0x{:08x})", static_cast<unsigned>(hr));
        return finish_failed_open_(hr);
    }
    config_.buffer_size = static_cast<int>(buffer_frames_);

    REFERENCE_TIME stream_latency = 0;
    const HRESULT latency_hr = audio_client_->GetStreamLatency(&stream_latency);
    if (wasapi_result_invalidates_route(latency_hr))
        return finish_failed_open_(latency_hr);
    if (SUCCEEDED(latency_hr) && stream_latency >= 0) {
        const auto route_instance_token = next_wasapi_route_instance_token();
        WasapiTimingValues values{};
        values.stream_latency_100ns =
            static_cast<std::uint64_t>(stream_latency);
        values.endpoint_buffer_frames = buffer_frames_;
        values.sample_rate_hz =
            static_cast<std::uint32_t>(config_.sample_rate);
        values.direction = flow_ == eCapture
            ? WasapiTimingDirection::capture
            : WasapiTimingDirection::render;
        audio_io_timing_.publish(make_wasapi_audio_io_timing(
            values, route_instance_token, 1));
        if (!audio_io_timing_.read()) {
            runtime::log_warn(
                "WASAPI: stream timing could not be represented without "
                "understating the endpoint path");
        }
    } else {
        runtime::log_warn(
            "WASAPI: stream latency unavailable (0x{:08x}); timing disabled",
            static_cast<unsigned>(latency_hr));
    }

    // Get the direction-specific service interface.
    if (flow_ == eCapture) {
        hr = audio_client_->GetService(
            __uuidof(IAudioCaptureClient),
            reinterpret_cast<void**>(&capture_client_));
        if (FAILED(hr)) {
            runtime::log_error(
                "WASAPI: could not get capture client (0x{:08x})",
                static_cast<unsigned>(hr));
            return finish_failed_open_(hr);
        }
    } else {
        hr = audio_client_->GetService(
            __uuidof(IAudioRenderClient),
            reinterpret_cast<void**>(&render_client_));
        if (FAILED(hr)) {
            runtime::log_error(
                "WASAPI: could not get render client (0x{:08x})",
                static_cast<unsigned>(hr));
            return finish_failed_open_(hr);
        }
    }

    // Pre-allocate planar channel buffers (used as output destinations
    // for render and as the input the user sees in BufferView<const>
    // for capture).
    channel_buffers_.resize(actual_channels_);
    channel_ptrs_.resize(actual_channels_);
    for (int ch = 0; ch < actual_channels_; ++ch) {
        channel_buffers_[ch].resize(buffer_frames_, 0.0f);
        channel_ptrs_[ch] = channel_buffers_[ch].data();
    }

    is_open_ = true;
    runtime::log_info(
        "WASAPI: opened {} device '{}' at {} Hz, buffer {} frames, {} channels",
        flow_ == eCapture ? "capture" : "render",
        info().name, config_.sample_rate, buffer_frames_, actual_channels_);
    return true;
}

HRESULT WasapiDevice::initialize_exclusive_(WAVEFORMATEX* fmt) {
    // The device must accept this exact format exclusively (S_OK). A closest-
    // match (S_FALSE) or unsupported result means the mix format can't be taken
    // exclusively here — honest-fail so the caller can fall back to shared.
    HRESULT hr = audio_client_->IsFormatSupported(
        AUDCLNT_SHAREMODE_EXCLUSIVE, fmt, nullptr);
    if (hr != S_OK) {
        runtime::log_warn("WASAPI: mix format unsupported in exclusive mode "
                          "(0x{:08x}); use shared mode", static_cast<unsigned>(hr));
        return FAILED(hr) ? hr : AUDCLNT_E_UNSUPPORTED_FORMAT;
    }

    // Drive at the device's MINIMUM period for the lowest exclusive latency.
    REFERENCE_TIME default_period = 0, min_period = 0;
    hr = audio_client_->GetDevicePeriod(&default_period, &min_period);
    if (FAILED(hr)) return hr;

    REFERENCE_TIME period = min_period;
    hr = audio_client_->Initialize(
        AUDCLNT_SHAREMODE_EXCLUSIVE,
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST,
        period, period, fmt, nullptr);

    // MSDN-documented retry: an unaligned buffer size means we must read back
    // the aligned frame count, recompute the period, and re-Activate a FRESH
    // client (the failed one cannot be reused for a second Initialize).
    if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
        UINT32 aligned_frames = 0;
        if (SUCCEEDED(audio_client_->GetBufferSize(&aligned_frames)) &&
            aligned_frames > 0 && fmt->nSamplesPerSec > 0) {
            period = static_cast<REFERENCE_TIME>(
                static_cast<double>(REFTIMES_PER_SEC) / fmt->nSamplesPerSec *
                    aligned_frames + 0.5);
            audio_client_->Release();
            audio_client_ = nullptr;
            hr = device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                   reinterpret_cast<void**>(&audio_client_));
            if (FAILED(hr)) return hr;
            hr = audio_client_->Initialize(
                AUDCLNT_SHAREMODE_EXCLUSIVE,
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST,
                period, period, fmt, nullptr);
        }
    }
    return hr;
}

HRESULT WasapiDevice::initialize_shared_low_latency_(WAVEFORMATEX* fmt) {
    // IAudioClient3 (Win10+) exposes the engine's glitch-free period range for a
    // given shared-mode format. We drive the stream at the MINIMUM period so the
    // shared engine buffer is as small as the driver permits. If the interface
    // or any of its calls is unavailable, the caller falls back to the standard
    // shared Initialize.
    IAudioClient3* client3 = nullptr;
    HRESULT hr = audio_client_->QueryInterface(
        __uuidof(IAudioClient3), reinterpret_cast<void**>(&client3));
    if (FAILED(hr) || client3 == nullptr) {
        return FAILED(hr) ? hr : E_NOINTERFACE;
    }

    // Query the supported shared-mode engine period range for this format.
    // Periods are expressed in frames at the format's sample rate.
    UINT32 default_period = 0, fundamental = 0, min_period = 0, max_period = 0;
    hr = client3->GetSharedModeEnginePeriod(
        fmt, &default_period, &fundamental, &min_period, &max_period);
    if (FAILED(hr)) {
        client3->Release();
        return hr;
    }

    // InitializeSharedAudioStream requires the requested period to be a valid
    // value in [min_period, max_period]. We want the lowest latency, so use the
    // minimum the engine reported. AUTOCONVERTPCM is NOT set: we already opened
    // at the device mix format, so no resampling is required.
    hr = client3->InitializeSharedAudioStream(
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST,
        min_period,
        fmt,
        nullptr);  // session GUID

    client3->Release();  // audio_client_ still holds the initialized stream
    return hr;
}

bool WasapiDevice::handle_route_invalidation_(HRESULT result) {
    if (!wasapi_result_invalidates_route(result))
        return false;
    is_running_.store(false, std::memory_order_release);
    audio_io_timing_.invalidate();
    route_invalidation_gate_.mark_pending();
    return true;
}

bool WasapiDevice::finish_failed_open_(HRESULT result) {
    handle_route_invalidation_(result);
    close();
    notify_route_invalidation_();
    return false;
}

void WasapiDevice::notify_route_invalidation_() {
    if (!route_invalidation_gate_.take_notification())
        return;

    runtime::log_warn(
        "WASAPI: route invalidated ({} stream); stopping and notifying host",
        flow_ == eCapture ? "capture" : "render");
    // Stop the loop. The thread is about to break; stop()/close() called from
    // the host (in response to the notification) will join us and release COM.
    // Notify the host so it can re-open the device. We do NOT attempt a
    // transparent in-place reopen — clean-stop + notify is the contract.
    if (owner_) owner_->fire_device_change();
}

void WasapiDevice::close() {
    if (render_client_)  { render_client_->Release();  render_client_  = nullptr; }
    if (capture_client_) { capture_client_->Release(); capture_client_ = nullptr; }
    if (audio_client_)   { audio_client_->Release();   audio_client_   = nullptr; }
    if (buffer_event_)   { CloseHandle(buffer_event_); buffer_event_   = nullptr; }
    if (stop_event_)     { CloseHandle(stop_event_);   stop_event_     = nullptr; }
    channel_buffers_.clear();
    channel_ptrs_.clear();
    audio_io_timing_.invalidate();
    is_open_ = false;
}

bool WasapiDevice::start(AudioCallback callback) {
    if (!is_open_) return false;
    callback_ = std::move(callback);
    sample_position_ = 0;

    // Reset stop event
    ResetEvent(stop_event_);

    // Pre-fill render buffer with silence so the first event fires
    // promptly. Capture has nothing to pre-fill; the first capture
    // packet arrives once Start() returns.
    if (flow_ == eRender) {
        BYTE* data = nullptr;
        HRESULT hr = render_client_->GetBuffer(buffer_frames_, &data);
        if (handle_route_invalidation_(hr)) {
            callback_ = nullptr;
            notify_route_invalidation_();
            return false;
        }
        if (SUCCEEDED(hr)) {
            std::memset(data, 0,
                buffer_frames_ * static_cast<UINT32>(engine_channels_) * sizeof(float));
            hr = render_client_->ReleaseBuffer(buffer_frames_, 0);
            if (handle_route_invalidation_(hr)) {
                callback_ = nullptr;
                notify_route_invalidation_();
                return false;
            }
        }
    }

    // Start the audio stream
    HRESULT hr = audio_client_->Start();
    if (handle_route_invalidation_(hr)) {
        callback_ = nullptr;
        notify_route_invalidation_();
        return false;
    }
    if (FAILED(hr)) {
        runtime::log_error("WASAPI: could not start audio client (0x{:08x})",
            static_cast<unsigned>(hr));
        return false;
    }

    is_running_.store(true, std::memory_order_release);

    // Launch the direction-specific I/O thread
    io_thread_ = std::thread([this] {
        if (flow_ == eCapture) capture_thread_func();
        else                    render_thread_func();
    });

    return true;
}

void WasapiDevice::stop() {
    const bool was_running = is_running_.exchange(false, std::memory_order_acq_rel);
    bool had_thread = false;

    // Signal the I/O thread to stop
    if (stop_event_) SetEvent(stop_event_);

    if (io_thread_.joinable()) {
        had_thread = true;
        if (io_thread_.get_id() == std::this_thread::get_id()) {
            io_thread_.detach();
        } else {
            io_thread_.join();
        }
    }

    if (audio_client_ && (was_running || had_thread)) {
        const HRESULT stop_hr = audio_client_->Stop();
        if (!handle_route_invalidation_(stop_hr)) {
            const HRESULT reset_hr = audio_client_->Reset();
            handle_route_invalidation_(reset_hr);
        }
    }

    callback_ = nullptr;
    notify_route_invalidation_();
}

DeviceInfo WasapiDevice::info() const {
    return WasapiSystem::query_device_info(device_);
}

std::optional<AudioIoTiming> WasapiDevice::audio_io_timing() const noexcept {
    return audio_io_timing_.read();
}

void WasapiDevice::render_thread_func() {
    // Set thread priority for real-time audio
    // AVRT would be ideal but requires linking avrt.lib — use high priority instead
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    HANDLE wait_handles[] = { buffer_event_, stop_event_ };

    while (is_running_.load(std::memory_order_relaxed)) {
        // Wait for buffer event or stop signal
        DWORD result = WaitForMultipleObjects(2, wait_handles, FALSE, 2000);

        if (result == WAIT_OBJECT_0 + 1) {
            // Stop event signaled
            break;
        }
        if (result == WAIT_TIMEOUT) {
            continue;
        }
        if (result != WAIT_OBJECT_0) {
            // Error
            runtime::log_error("WASAPI: wait failed ({})", result);
            break;
        }

        UINT32 available = buffer_frames_;
        HRESULT hr = S_OK;
        if (config_.share_mode != ShareMode::exclusive) {
            // How many frames are available in the shared render buffer?
            UINT32 padding = 0;
            hr = audio_client_->GetCurrentPadding(&padding);
            if (handle_route_invalidation_(hr)) break;
            if (FAILED(hr)) continue;
            available = buffer_frames_ - padding;
        }
        if (available == 0) continue;

        // Get the output buffer from WASAPI
        BYTE* data = nullptr;
        hr = render_client_->GetBuffer(available, &data);
        if (handle_route_invalidation_(hr)) break;
        if (FAILED(hr)) continue;

        auto* interleaved = reinterpret_cast<float*>(data);

        if (callback_) {
            // Resize channel buffers if needed
            for (int ch = 0; ch < actual_channels_; ++ch) {
                if (channel_buffers_[ch].size() < available) {
                    channel_buffers_[ch].resize(available);
                    channel_ptrs_[ch] = channel_buffers_[ch].data();
                }
                // Clear the buffers
                std::memset(channel_ptrs_[ch], 0, available * sizeof(float));
            }

            // Call the user callback with non-interleaved buffers
            BufferView<const float> input_view;  // No input on render path
            BufferView<float> output_view(channel_ptrs_.data(),
                static_cast<size_t>(actual_channels_), available);

            CallbackContext ctx;
            ctx.sample_rate = config_.sample_rate;
            ctx.buffer_size = static_cast<int>(available);
            ctx.sample_position = sample_position_;

            callback_(input_view, output_view, ctx);

            // Interleave with the device's stride and silence channels that
            // were not exposed to the callback.
            interleave_render_buffer(interleaved, available, engine_channels_,
                                     channel_ptrs_.data(), actual_channels_);
        } else {
            // Silence
            std::memset(data, 0,
                        available * static_cast<UINT32>(engine_channels_) * sizeof(float));
        }

        hr = render_client_->ReleaseBuffer(available, 0);
        if (handle_route_invalidation_(hr)) break;
        sample_position_ += available;
    }
    notify_route_invalidation_();
}

// ── Capture thread ──────────────────────────────────────────────────
//
// WASAPI capture is event-driven the same way render is: the buffer
// event fires when a packet is ready. Each iteration we drain every
// available packet, deinterleave it into the per-channel buffers,
// and hand the user the input BufferView. There's no output to fill,
// so the user's output buffer is empty.
//
// Discontinuity / silent packets are reported via the AUDCLNT_BUFFERFLAGS
// returned by GetBuffer; we honor AUDCLNT_BUFFERFLAGS_SILENT by
// memset-ing the input to zero rather than copying garbage.
void WasapiDevice::capture_thread_func() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    HANDLE wait_handles[] = { buffer_event_, stop_event_ };

    while (is_running_.load(std::memory_order_relaxed)) {
        DWORD result = WaitForMultipleObjects(2, wait_handles, FALSE, 2000);

        if (result == WAIT_OBJECT_0 + 1) break;          // stop event
        if (result == WAIT_TIMEOUT)      continue;
        if (result != WAIT_OBJECT_0) {
            runtime::log_error("WASAPI capture: wait failed ({})", result);
            break;
        }

        // Drain all packets that arrived while we were sleeping. WASAPI
        // returns packets one at a time; we keep going until
        // GetNextPacketSize == 0.
        UINT32 packet_frames = 0;
        HRESULT hr = capture_client_->GetNextPacketSize(&packet_frames);
        if (handle_route_invalidation_(hr)) break;
        if (FAILED(hr)) continue;

        while (packet_frames > 0 && is_running_.load(std::memory_order_relaxed)) {
            BYTE*  data         = nullptr;
            UINT32 frames       = 0;
            DWORD  flags        = 0;

            hr = capture_client_->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (handle_route_invalidation_(hr)) break;
            if (FAILED(hr) || frames == 0) {
                if (SUCCEEDED(hr)) {
                    hr = capture_client_->ReleaseBuffer(frames);
                    handle_route_invalidation_(hr);
                }
                break;
            }

            // Resize per-channel buffers if the packet is bigger than
            // we pre-allocated for.
            for (int ch = 0; ch < actual_channels_; ++ch) {
                if (channel_buffers_[ch].size() < frames) {
                    channel_buffers_[ch].resize(frames);
                    channel_ptrs_[ch] = channel_buffers_[ch].data();
                }
            }

            const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            if (silent || data == nullptr) {
                for (int ch = 0; ch < actual_channels_; ++ch) {
                    std::memset(channel_ptrs_[ch], 0, frames * sizeof(float));
                }
            } else {
                // Deinterleave WASAPI's packed format into planar
                // per-channel buffers. WASAPI gives us the device's
                // mix format which we already negotiated to float.
                auto* src = reinterpret_cast<const float*>(data);
                // Source stride is engine_channels_ (the WASAPI mix
                // format), even when the user asked for fewer channels.
                // Copy only actual_channels_ into the planar output;
                // any extra source channels are intentionally dropped.
                for (UINT32 frame = 0; frame < frames; ++frame) {
                    for (int ch = 0; ch < actual_channels_; ++ch) {
                        channel_ptrs_[ch][frame] =
                            src[frame * engine_channels_ + ch];
                    }
                }
            }

            hr = capture_client_->ReleaseBuffer(frames);
            if (handle_route_invalidation_(hr)) break;

            if (callback_) {
                // Capture has no output buffer to fill — the user gets
                // an empty BufferView<float>. They can still react
                // (forwarding to a render device, recording to disk,
                // running analysis) — same model as portaudio's
                // input-only callback.
                BufferView<const float> input_view(
                    const_cast<const float**>(channel_ptrs_.data()),
                    static_cast<size_t>(actual_channels_), frames);
                BufferView<float> output_view;

                CallbackContext ctx;
                ctx.sample_rate = config_.sample_rate;
                ctx.buffer_size = static_cast<int>(frames);
                ctx.sample_position = sample_position_;

                callback_(input_view, output_view, ctx);
            }

            sample_position_ += frames;

            hr = capture_client_->GetNextPacketSize(&packet_frames);
            if (handle_route_invalidation_(hr)) break;
            if (FAILED(hr)) break;
        }
    }
    notify_route_invalidation_();
}

std::wstring WasapiDevice::get_device_name(IMMDevice* device) {
    IPropertyStore* props = nullptr;
    HRESULT hr = device->OpenPropertyStore(STGM_READ, &props);
    if (FAILED(hr)) return L"Unknown";

    PROPVARIANT var;
    PropVariantInit(&var);
    hr = props->GetValue(PKEY_Device_FriendlyName, &var);

    std::wstring name;
    if (SUCCEEDED(hr) && var.vt == VT_LPWSTR) {
        name = var.pwszVal;
    } else {
        name = L"Unknown";
    }

    PropVariantClear(&var);
    props->Release();
    return name;
}

std::string WasapiDevice::wide_to_utf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    int size = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(),
        static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    std::string result(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(),
        static_cast<int>(wide.size()), result.data(), size, nullptr, nullptr);
    return result;
}

// ── WasapiSystem ─────────────────────────────────────────────────────────

// IMMNotificationClient — hotplug receiver for WASAPI.
//
// Windows calls our OnDeviceAdded / OnDeviceRemoved / OnDeviceStateChanged /
// OnDefaultDeviceChanged on a background thread owned by mmdevapi. We
// forward them into AudioSystem::fire_device_change so UI code subscribed
// via on_device_change sees hotplug without polling.
class WasapiNotificationClient : public IMMNotificationClient {
public:
    explicit WasapiNotificationClient(WasapiSystem* owner) : owner_(owner) {}

    // IUnknown — COM refcounting is touched from mmdevapi's background
    // threads during hotplug, so the counter must be atomic. Plain
    // `++`/`--` can race with the default-device-change thread.
    ULONG STDMETHODCALLTYPE AddRef() override  {
        return static_cast<ULONG>(
            refcount_.fetch_add(1, std::memory_order_acq_rel) + 1);
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG prev = static_cast<ULONG>(
            refcount_.fetch_sub(1, std::memory_order_acq_rel));
        if (prev == 1) delete this;
        return prev - 1;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    // IMMNotificationClient — all forward through fire_device_change.
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR)             override { if (owner_) owner_->fire_device_change(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR)           override { if (owner_) owner_->fire_device_change(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { if (owner_) owner_->fire_device_change(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow, ERole, LPCWSTR) override { if (owner_) owner_->fire_device_change(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    WasapiSystem* owner_;
    std::atomic<LONG> refcount_{1};
};

WasapiSystem::WasapiSystem() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    com_initialized_ = SUCCEEDED(hr) || hr == S_FALSE;  // S_FALSE = already initialized

    hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator),
        reinterpret_cast<void**>(&enumerator_));
    if (FAILED(hr)) {
        runtime::log_error("WASAPI: could not create device enumerator (0x{:08x})", static_cast<unsigned>(hr));
        enumerator_ = nullptr;
        return;
    }

    // Register hotplug notifier.
    notifier_ = new WasapiNotificationClient(this);
    if (FAILED(enumerator_->RegisterEndpointNotificationCallback(notifier_))) {
        runtime::log_warn("WASAPI: RegisterEndpointNotificationCallback failed; "
                          "device hotplug will not notify AudioSystem listeners");
        notifier_->Release();
        notifier_ = nullptr;
    }
}

WasapiSystem::~WasapiSystem() {
    if (enumerator_ && notifier_) {
        enumerator_->UnregisterEndpointNotificationCallback(notifier_);
    }
    if (notifier_) notifier_->Release();
    if (enumerator_) enumerator_->Release();
    if (com_initialized_) CoUninitialize();
}

DeviceInfo WasapiSystem::query_device_info(IMMDevice* device) {
    DeviceInfo info;

    // Get device ID
    LPWSTR device_id = nullptr;
    if (SUCCEEDED(device->GetId(&device_id))) {
        info.id = WasapiDevice::wide_to_utf8(device_id);
        CoTaskMemFree(device_id);
    }

    // Get friendly name
    info.name = WasapiDevice::wide_to_utf8(WasapiDevice::get_device_name(device));

    // Get channel count and sample rate from the mix format
    IAudioClient* client = nullptr;
    HRESULT hr = device->Activate(
        __uuidof(IAudioClient), CLSCTX_ALL,
        nullptr, reinterpret_cast<void**>(&client));
    if (SUCCEEDED(hr) && client) {
        WAVEFORMATEX* format = nullptr;
        hr = client->GetMixFormat(&format);
        if (SUCCEEDED(hr) && format) {
            info.max_output_channels = static_cast<int>(format->nChannels);
            info.sample_rates.push_back(static_cast<double>(format->nSamplesPerSec));
            CoTaskMemFree(format);
        }
        client->Release();
    }

    // Standard buffer sizes
    info.buffer_sizes = {64, 128, 256, 512, 1024, 2048, 4096};

    return info;
}

std::vector<DeviceInfo> WasapiSystem::enumerate_devices() {
    std::vector<DeviceInfo> devices;
    if (!enumerator_) return devices;

    // Get the default output device ID for comparison
    IMMDevice* default_out = nullptr;
    std::string default_out_id;
    if (SUCCEEDED(enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &default_out))) {
        LPWSTR id = nullptr;
        if (SUCCEEDED(default_out->GetId(&id))) {
            default_out_id = WasapiDevice::wide_to_utf8(id);
            CoTaskMemFree(id);
        }
        default_out->Release();
    }

    IMMDevice* default_in = nullptr;
    std::string default_in_id;
    if (SUCCEEDED(enumerator_->GetDefaultAudioEndpoint(eCapture, eConsole, &default_in))) {
        LPWSTR id = nullptr;
        if (SUCCEEDED(default_in->GetId(&id))) {
            default_in_id = WasapiDevice::wide_to_utf8(id);
            CoTaskMemFree(id);
        }
        default_in->Release();
    }

    // Enumerate render (output) devices
    IMMDeviceCollection* collection = nullptr;
    HRESULT hr = enumerator_->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection);
    if (SUCCEEDED(hr) && collection) {
        UINT count = 0;
        collection->GetCount(&count);
        for (UINT i = 0; i < count; ++i) {
            IMMDevice* device = nullptr;
            if (SUCCEEDED(collection->Item(i, &device))) {
                auto info = query_device_info(device);
                info.is_default_output = (info.id == default_out_id);
                devices.push_back(std::move(info));
                device->Release();
            }
        }
        collection->Release();
    }

    // Enumerate capture (input) devices
    hr = enumerator_->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection);
    if (SUCCEEDED(hr) && collection) {
        UINT count = 0;
        collection->GetCount(&count);
        for (UINT i = 0; i < count; ++i) {
            IMMDevice* device = nullptr;
            if (SUCCEEDED(collection->Item(i, &device))) {
                auto info = query_device_info(device);
                info.max_input_channels = info.max_output_channels;
                info.max_output_channels = 0;
                info.is_default_input = (info.id == default_in_id);
                devices.push_back(std::move(info));
                device->Release();
            }
        }
        collection->Release();
    }

    return devices;
}

std::unique_ptr<AudioDevice> WasapiSystem::create_device(const std::string& device_id) {
    if (!enumerator_) return nullptr;

    IMMDevice* device = nullptr;
    if (device_id.empty()) {
        // Use default output device
        HRESULT hr = enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (FAILED(hr)) {
            runtime::log_error("WASAPI: could not get default output device (0x{:08x})", static_cast<unsigned>(hr));
            return nullptr;
        }
    } else {
        // Convert UTF-8 ID to wide string
        int wide_len = MultiByteToWideChar(CP_UTF8, 0, device_id.c_str(),
            static_cast<int>(device_id.size()), nullptr, 0);
        std::wstring wide_id(wide_len, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, device_id.c_str(),
            static_cast<int>(device_id.size()), wide_id.data(), wide_len);

        HRESULT hr = enumerator_->GetDevice(wide_id.c_str(), &device);
        if (FAILED(hr)) {
            runtime::log_error("WASAPI: could not get device '{}' (0x{:08x})", device_id, static_cast<unsigned>(hr));
            return nullptr;
        }
    }

    // Query the endpoint's data flow so the WasapiDevice knows whether
    // to take the render or capture path. Default to render if the
    // query fails (matches the prior behavior and the empty-id branch
    // above).
    EDataFlow flow = eRender;
    IMMEndpoint* endpoint = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(IMMEndpoint),
                                         reinterpret_cast<void**>(&endpoint)))
        && endpoint) {
        endpoint->GetDataFlow(&flow);
        endpoint->Release();
    }

    auto wasapi_device = std::make_unique<WasapiDevice>(device, flow);
    // Wire the back-pointer so the I/O thread can fire device-change on
    // AUDCLNT_E_DEVICE_INVALIDATED (W4b). WasapiSystem outlives the devices it
    // creates in normal usage; the device clears nothing on its side, it just
    // calls fire_device_change() through this pointer.
    wasapi_device->set_owner(this);
    return wasapi_device;
}

DeviceInfo WasapiSystem::default_output_device() {
    if (!enumerator_) return {};
    IMMDevice* device = nullptr;
    if (FAILED(enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &device))) return {};
    auto info = query_device_info(device);
    info.is_default_output = true;
    device->Release();
    return info;
}

DeviceInfo WasapiSystem::default_input_device() {
    if (!enumerator_) return {};
    IMMDevice* device = nullptr;
    if (FAILED(enumerator_->GetDefaultAudioEndpoint(eCapture, eConsole, &device))) return {};
    auto info = query_device_info(device);
    info.is_default_input = true;
    info.max_input_channels = info.max_output_channels;
    info.max_output_channels = 0;
    device->Release();
    return info;
}

} // namespace pulp::audio::win

// Factory function
namespace pulp::audio {

std::optional<AudioIoTiming> query_audio_io_timing(
    const AudioDevice& device) noexcept {
    const auto* wasapi = dynamic_cast<const win::WasapiDevice*>(&device);
    return wasapi ? wasapi->audio_io_timing() : std::nullopt;
}

std::unique_ptr<AudioSystem> create_audio_system() {
    return std::make_unique<win::WasapiSystem>();
}

} // namespace pulp::audio
