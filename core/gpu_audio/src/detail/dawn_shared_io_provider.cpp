#include "dawn_shared_io_provider.hpp"
#include "dawn_shared_io_a2_program.hpp"
#include "dawn_shared_io_convolution_session.hpp"
#include "dawn_shared_io_wavenet_program.hpp"
#include "wavenet_layer_wgsl.hpp"

#include "a1_wavenet_wgsl.hpp"
#include "a2_wgsl.hpp"
#include "dawn_submission_tracker.hpp"
#include "gpu_compute_acquisition.hpp"
#include "provider_dawn_bootstrap.hpp"
#include "shared_spectral_kernels.hpp"
#include "software_adapter.hpp"
#include <cmath>
#include <pulp/signal/windowing.hpp>

// In a Vellum-UI tree Dawn is Vellum's provider library, which exports the
// wgpu C API and gpu-runtime's native Dawn bootstrap but not Dawn's native API
// or its proc-table installer, so neither header is used there.
#if !defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER)
#include "dawn/dawn_proc.h"
#include "dawn/native/DawnNative.h"
#endif
#include "dawn/dawn_version.h"
#include "webgpu/webgpu_cpp.h"

// The provider uses gpu-runtime's coordinator exactly when the build forwards
// the device layer to gpu-runtime: the same PULP_GPU_RUNTIME fact every Pulp
// device header reads, so the two can never disagree and install twice.
#if defined(PULP_GPU_RUNTIME)
#include <gpu_runtime/dawn_bootstrap.hpp>
#include <gpu_runtime/dawn_native_bootstrap.hpp>
#endif
#if defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER) && !defined(PULP_GPU_RUNTIME)
#error "the Dawn shared-I/O provider on Vellum's provider library needs gpu-runtime"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <sstream>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace pulp::gpu_audio::detail {

namespace {

constexpr auto kDrainLimit = std::chrono::seconds(15);
constexpr auto kScopeGrace = std::chrono::milliseconds(250);
constexpr auto kMaxCompletionWaitNs =
    static_cast<std::uint64_t>(std::chrono::nanoseconds::max().count());
constexpr std::size_t kWaitAnyBatchSize = 64;
constexpr std::uint64_t kDefaultCompletionWaitNs = 1'000'000;

std::string revision(const std::uint8_t* bytes) {
    if (bytes == nullptr)
        return {};
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (std::size_t i = 0; i < dawn::kDawnVersion.size(); ++i)
        out << std::setw(2) << unsigned(bytes[i]);
    return out.str();
}

// Dawn's native loss state, read directly where Dawn's native API is linked.
// It closes the lag before a device-lost callback is delivered. Vellum's
// provider library does not export it, so there the device_lost flag, which
// that callback sets, and the queue and error-scope results gate readable
// success on their own.
bool native_device_lost([[maybe_unused]] const wgpu::Device& device) noexcept {
#if defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER)
    return false;
#else
    return dawn::native::IsDeviceLost(device.Get());
#endif
}

struct ProcBootstrap {
    std::mutex mutex;
    std::string revision;
    std::uint64_t installs = 0;
};

ProcBootstrap& proc_bootstrap() {
    static ProcBootstrap state;
    return state;
}

#if defined(PULP_GPU_RUNTIME) && !defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER)
// gpu-runtime's coordinator owns the image's proc table. Pulp supplies this
// callback only for the test-only proc-table interposer; production uses the
// native bootstrap. Both pass through the coordinator's revision, re-entry and
// exception boundary.
struct OverrideBootstrap {
    std::string expected;
    const DawnProcTable* override = nullptr;
};

gpu_runtime::DawnBootstrapResult install_override(const gpu_runtime::DawnBootstrapRequest& request,
                                                  void* opaque, std::string* error) {
    const auto* context = static_cast<const OverrideBootstrap*>(opaque);
    const auto header = revision(dawn::kDawnVersion.data());
    const auto proc = revision(dawnProcGetVersion());
    const DawnProcTable& native = dawn::native::GetProcs();
    const auto native_revision = revision(native.version);
    const auto* selected =
        context == nullptr || context->override == nullptr ? &native : context->override;
    if (context == nullptr || request.abi_version != gpu_runtime::kDawnBootstrapAbiVersion ||
        request.expected_dawn_revision != context->expected || header.empty() || header != proc ||
        header != native_revision || header != context->expected ||
        revision(selected->version) != header) {
        if (error != nullptr)
            *error = "provider_identity_mismatch";
        return gpu_runtime::DawnBootstrapResult::identity_mismatch;
    }
    dawnProcSetProcs(selected);
    return gpu_runtime::DawnBootstrapResult::ready;
}
#endif

bool install_exact_proc_table(const std::string& expected, const void* override_for_testing,
                              std::string& reason) {
#if defined(PULP_GPU_RUNTIME)
    const auto header = gpu_runtime::native_dawn_revision();
    if (header.empty() || (!expected.empty() && expected != header)) {
        reason = "provider_identity_mismatch";
        return false;
    }

    std::string coordinator_error;
    bool registered = false;
#if defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER)
    // Vellum's provider library installs only its own native proc table; a
    // test interposer has no way in, so it is refused rather than ignored.
    if (override_for_testing != nullptr) {
        reason = "proc_override_unsupported_on_provider";
        return false;
    }
    // The device layer's installer policy bootstraps Dawn, or runs the host's
    // installer, and returns true only once the proc table is usable.
    registered = ensure_provider_dawn_bootstrap(&coordinator_error);
    if (!registered) {
        reason = coordinator_error.empty() ? "dawn_bootstrap_failed" : coordinator_error;
        return false;
    }
#else
    if (override_for_testing != nullptr) {
        OverrideBootstrap context{
            .expected = header,
            .override = static_cast<const DawnProcTable*>(override_for_testing),
        };
        registered = gpu_runtime::register_dawn_bootstrap(
            {.abi_version = gpu_runtime::kDawnBootstrapAbiVersion,
             .callback = &install_override,
             .context = &context},
            header, &coordinator_error);
    } else {
        registered = gpu_runtime::register_native_dawn_bootstrap({}, &coordinator_error);
    }
    if (!registered || !gpu_runtime::dawn_bootstrap_is_registered(&coordinator_error)) {
        reason = coordinator_error.empty() ? "dawn_bootstrap_failed" : coordinator_error;
        return false;
    }
#endif

    auto& bootstrap = proc_bootstrap();
    std::lock_guard lock(bootstrap.mutex);
    if (bootstrap.installs != 0) {
        if (bootstrap.revision != header) {
            reason = "second_provider_identity_mismatch";
            return false;
        }
        return true;
    }
    bootstrap.revision = header;
    bootstrap.installs = 1;
    return true;
#else
    const auto header = revision(dawn::kDawnVersion.data());
    const auto proc = revision(dawnProcGetVersion());
    const DawnProcTable& native = dawn::native::GetProcs();
    const auto native_revision = revision(native.version);
    if (header.empty() || header != proc || header != native_revision ||
        (!expected.empty() && expected != header)) {
        reason = "provider_identity_mismatch";
        return false;
    }

    auto& bootstrap = proc_bootstrap();
    std::lock_guard lock(bootstrap.mutex);
    if (bootstrap.installs != 0) {
        if (bootstrap.revision != header) {
            reason = "second_provider_identity_mismatch";
            return false;
        }
        return true;
    }
    const auto* selected = override_for_testing == nullptr
                               ? &native
                               : static_cast<const DawnProcTable*>(override_for_testing);
    if (revision(selected->version) != header) {
        reason = "override_provider_identity_mismatch";
        return false;
    }
    dawnProcSetProcs(selected);
    bootstrap.revision = header;
    bootstrap.installs = 1;
    return true;
#endif
}

std::optional<std::size_t> round_up(std::size_t size, std::size_t alignment) {
    if (alignment == 0 || size > std::numeric_limits<std::size_t>::max() - (alignment - 1))
        return std::nullopt;
    return ((size + alignment - 1) / alignment) * alignment;
}

std::string copy_string(wgpu::StringView value) {
    if (value.data == nullptr)
        return {};
    const auto length = value.length == wgpu::kStrlen ? std::strlen(value.data) : value.length;
    return {value.data, length};
}

std::string backend_name(wgpu::BackendType backend) {
    switch (backend) {
    case wgpu::BackendType::Metal:
        return "metal";
    case wgpu::BackendType::Vulkan:
        return "vulkan";
    case wgpu::BackendType::D3D11:
        return "d3d11";
    case wgpu::BackendType::D3D12:
        return "d3d12";
    case wgpu::BackendType::OpenGL:
        return "opengl";
    case wgpu::BackendType::OpenGLES:
        return "opengles";
    case wgpu::BackendType::WebGPU:
        return "webgpu";
    case wgpu::BackendType::Null:
        return "null";
    case wgpu::BackendType::Undefined:
        return {};
    }
    return {};
}

} // namespace

constexpr auto kSharedIoFftWgsl = R"wgsl(
// One radix-2 Stockham auto-sort FFT pass over interleaved complex data.
// Result is naturally ordered (no separate bit-reversal pass). log2(N) passes
// ping-pong between two buffers; `ns` doubles each pass (1, 2, 4, ... N/2).
// sign = -1 forward, +1 inverse (the host applies the 1/N inverse scale).
// Reference: Lloyd/Boyd/Govindaraju, "Fast Computation of General Fourier
// Transforms on GPUs" (Stockham radix-2 formulation).

struct FftParams {
    n     : u32,
    ns    : u32,
    sign  : f32,
    batch : u32,   // number of independent transforms packed back-to-back
};

@group(0) @binding(0) var<storage, read>       src    : array<f32>;
@group(0) @binding(1) var<storage, read_write> dst    : array<f32>;
@group(0) @binding(2) var<uniform>             params : FftParams;

const PI : f32 = 3.1415926535897932;

// Batched radix-2 Stockham pass. Each of `batch` transforms occupies a
// contiguous n-complex span; thread tid maps to (transform b, butterfly j).
// batch == 1 is bit-for-bit identical to the single-transform path.
@compute @workgroup_size(256)
fn main(@builtin(global_invocation_id) gid : vec3u) {
    let half = params.n / 2u;
    let tid = gid.x;
    if (tid >= params.batch * half) {
        return;
    }
    let b = tid / half;
    let j = tid - b * half;
    let base = b * params.n;   // complex-element offset of this transform

    let v0_re = src[2u * (base + j)];
    let v0_im = src[2u * (base + j) + 1u];
    let k = j + half;
    let v1_re = src[2u * (base + k)];
    let v1_im = src[2u * (base + k) + 1u];

    let angle = params.sign * 2.0 * PI * f32(j % params.ns) / f32(params.ns * 2u);
    let tw_re = cos(angle);
    let tw_im = sin(angle);

    // u1 = twiddle * v1
    let u1_re = tw_re * v1_re - tw_im * v1_im;
    let u1_im = tw_re * v1_im + tw_im * v1_re;

    let y0_re = v0_re + u1_re;
    let y0_im = v0_im + u1_im;
    let y1_re = v0_re - u1_re;
    let y1_im = v0_im - u1_im;

    let idxD = (j / params.ns) * params.ns * 2u + (j % params.ns);
    dst[2u * (base + idxD)]                   = y0_re;
    dst[2u * (base + idxD) + 1u]              = y0_im;
    dst[2u * (base + idxD + params.ns)]       = y1_re;
    dst[2u * (base + idxD + params.ns) + 1u]  = y1_im;
}
)wgsl";

// WaveNet activations are column rings: stream sample n of an activation lives
// in column (n & mask), where n = pos[0] + t and pos[0] is the stream position
// of the block's first sample. Ring sizes are powers of two holding at least the
// layer's causal reach plus one block, so the history a block needs is read in
// place and nothing is copied between blocks. pos is device-resident: the last
// dispatch of every submitted block advances it by B (wavenet_advance), so only
// blocks that actually execute move the stream, in queue order.
constexpr auto kSharedIoWavenetRechannelWgsl = R"wgsl(
struct P { in_ch:u32, out_ch:u32, B:u32, woff:u32, src_mask:u32, dst_mask:u32, src_ring:u32, p1:u32 };
@group(0) @binding(0) var<storage, read> wts:array<f32>;
@group(0) @binding(1) var<storage, read> src:array<f32>;
@group(0) @binding(2) var<storage, read_write> dst:array<f32>;
@group(0) @binding(3) var<uniform> p:P;
@group(0) @binding(4) var<storage, read> pos:array<u32>;
@compute @workgroup_size(64) fn main(@builtin(global_invocation_id) id:vec3u) {
 let t=id.x; if(t>=p.B){return;}
 let n=pos[0]+t;
 let si=select(t,n&p.src_mask,p.src_ring==1u)*p.in_ch; let di=(n&p.dst_mask)*p.out_ch;
 for(var oc=0u;oc<p.out_ch;oc++){var v=0.0;let wb=p.woff+oc*p.in_ch;
  for(var ic=0u;ic<p.in_ch;ic++){v+=wts[wb+ic]*src[si+ic];}
  dst[di+oc]=v;
 }
}
)wgsl";
// One layer: the WGSL is shared with GpuCompute (wavenet_layer_wgsl.hpp). The
// program is an instance group of one, so binding 6 is the stream-position
// buffer below ([0] position, [1] weight count, [2] block size).
constexpr auto kSharedIoWavenetLayerWgsl = pulp::render::detail::kWavenetLayerWgsl;
// Advances the stream position by one block (pos[2] holds B); the last
// dispatch of every WaveNet block.
constexpr auto kSharedIoWavenetAdvanceWgsl = R"wgsl(
@group(0) @binding(0) var<storage, read_write> pos:array<u32>;
@compute @workgroup_size(1) fn main(){ pos[0]=pos[0]+pos[2]; }
)wgsl";
constexpr auto kSharedIoWavenetHeadWgsl = R"wgsl(
struct P { C:u32,H:u32,B:u32,hr_w:u32,hr_b:u32,bias:u32,p0:u32,p1:u32 };
@group(0) @binding(0) var<storage,read> wts:array<f32>; @group(0) @binding(1) var<storage,read> acc:array<f32>; @group(0) @binding(2) var<storage,read_write> outp:array<f32>; @group(0) @binding(3) var<uniform> p:P;
@compute @workgroup_size(64) fn main(@builtin(global_invocation_id) id:vec3u){let t=id.x;if(t>=p.B){return;}for(var oc=0u;oc<p.H;oc++){var v=0.0;if(p.bias==1u){v=wts[p.hr_b+oc];}for(var ic=0u;ic<p.C;ic++){v+=wts[p.hr_w+oc*p.C+ic]*acc[t*p.C+ic];}outp[t*p.H+oc]=v;}}
)wgsl";
constexpr auto kSharedIoWavenetScaleWgsl = R"wgsl(
struct P { B:u32,H:u32,scale:f32,p0:u32 }; @group(0) @binding(0) var<storage,read> src:array<f32>; @group(0) @binding(1) var<storage,read_write> dst:array<f32>; @group(0) @binding(2) var<uniform> p:P;
@compute @workgroup_size(64) fn main(@builtin(global_invocation_id) id:vec3u){let t=id.x;if(t<p.B){dst[t]=src[t*p.H]*p.scale;}}
)wgsl";

constexpr auto kSharedIoMulWgsl = R"wgsl(
@group(0) @binding(0) var<storage,read> a:array<f32>;
@group(0) @binding(1) var<storage,read> ir:array<f32>;
@group(0) @binding(2) var<storage,read_write> out:array<f32>;
@compute @workgroup_size(256) fn main(@builtin(global_invocation_id) id:vec3u) { let i=id.x; let p=i*2u; if(p+1u>=arrayLength(&a)){return;} let k=p%(arrayLength(&ir)); let ar=a[p];let ai=a[p+1u];let br=ir[k];let bi=ir[k+1u];out[p]=ar*br-ai*bi;out[p+1u]=ar*bi+ai*br; })wgsl";

struct DawnSharedIoProvider::Impl {
    struct RequestAdapter {
        std::atomic<bool> done{false};
        wgpu::RequestAdapterStatus status = wgpu::RequestAdapterStatus::Error;
        wgpu::Adapter adapter;
    };
    struct RequestDevice {
        std::atomic<bool> done{false};
        wgpu::RequestDeviceStatus status = wgpu::RequestDeviceStatus::Error;
        wgpu::Device device;
    };
    struct ErrorScopeBatch {
        using Pin = std::shared_ptr<ErrorScopeBatch>;
        std::atomic<unsigned> remaining{0};
        std::atomic<bool> failed{false};
        std::atomic<std::uint64_t> validation_errors{0};
        // Each userdata slot holds this batch until its callback starts, even
        // if initialization fails and the device is then destroyed.
        std::array<Pin, kDawnErrorScopeCount> pins{};
    };
    struct Disposal {
        std::atomic<bool> observed{false};
    };
    struct Submission {
        struct ScopeCallback {
            Submission* submission = nullptr;
            unsigned index = 0;
        };

        std::atomic<int> queue{0};
        std::atomic<int> scope{0};
        std::atomic<unsigned> scopes_pending{0};
        std::atomic<bool> scope_error{false};
        std::atomic<bool> validation_error{false};
        std::atomic<int> readback{0};
        std::atomic<int> timestamp{0};
        std::array<std::atomic<bool>, 3> scope_completed{};
        DawnSubmissionTracker tracker;
        SlotToken token;
        std::shared_ptr<SharedIoTerminalInbox> inbox;
        // Future ids are retained until their callbacks have been consumed.
        // Dawn callbacks may be delivered by WaitAny or ProcessEvents, and a
        // stack-local Future would otherwise leave the dispatcher with no
        // safe way to wait for the exact submission it owns.
        wgpu::Future queue_future{};
        // ProcessEvents-owned; never mix mapping futures into queue timed waits.
        wgpu::Future readback_future{};
        // Timestamp mapping is diagnostic-only but remains part of the
        // accepted submission lifetime. A slot cannot be destroyed while its
        // map callback is still able to touch the readback buffer.
        wgpu::Future timestamp_future{};
        std::array<wgpu::Future, 3> scope_futures{};
        std::array<ScopeCallback, 3> scope_callbacks{};
        std::optional<SharedIoTerminalStatus> pending_terminal;
        std::uint64_t generation = 0;
        bool queue_consumed = false;
        bool scope_consumed = false;
        bool readback_consumed = false;
        bool timestamp_consumed = false;
        bool accepted = false;
        bool a2_block = false;
        int forced_queue_result = 0;
        std::optional<SharedIoTerminalInbox::CompletionClaim> held_busy_claim;
        bool held_busy_released = false;
        bool timestamp_available = false;
        std::uint64_t timestamp_elapsed_ns = 0;
    };
    struct Slot {
        std::uint32_t index = 0;
        void* input = nullptr;
        void* output = nullptr;
        std::size_t input_bytes = 0;
        std::size_t output_bytes = 0;
        std::size_t input_logical_bytes = 0;
        std::size_t output_logical_bytes = 0;
        Disposal input_disposal;
        Disposal output_disposal;
        wgpu::Buffer input_buffer;
        wgpu::Buffer output_buffer;
        wgpu::Buffer readback_buffer;
        wgpu::QuerySet timestamp_queries;
        wgpu::Buffer timestamp_resolve;
        wgpu::Buffer timestamp_readback;
        bool input_disposal_expected = false;
        bool output_disposal_expected = false;
        std::uint64_t handle_generation = 0;
        wgpu::BindGroup bind_group;
        Submission submission;
        bool retired = false;
        bool backing_published = false;
        std::uint64_t allocation_identity = 0;
    };

    struct ConvolutionPlan {
        std::uint32_t fft_size = 0, channels = 0, logical_frames = 0, log2 = 0;
        std::size_t bytes = 0;
        wgpu::ComputePipeline fft, multiply;
        wgpu::Buffer ir;
        std::uint32_t spectral_hop = 0;
        std::uint64_t last_sequence = 0;
        bool has_sequence = false;
        wgpu::Buffer spectral_state;
        wgpu::ComputePipeline append, window, ola, output;
        std::vector<wgpu::Buffer> forward_uniforms, inverse_uniforms;
        struct SlotGroups {
            // Submissions from different arena slots may overlap. Keep every
            // writable FFT intermediate slot-local; only immutable IR and
            // uniforms are shared by the prepared program.
            wgpu::Buffer a, b, product;
            wgpu::Buffer windowed, synthesized;
            wgpu::BindGroup append, window, ola, output;
            std::vector<wgpu::BindGroup> forward, inverse;
            wgpu::BindGroup multiply;
        };
        std::vector<SlotGroups> slots;
    };
    std::unique_ptr<ConvolutionPlan> convolution;
    struct WavenetPlan {
        struct Array {
            std::uint32_t channels = 0, head_size = 0, layers = 0;
            std::uint32_t samples_per_group = 1; // layer-shader samples per workgroup
            std::vector<std::uint32_t> pads;
            // One column ring per activation carries the causal stream state.
            // The rings belong to the stream, not to a transport slot: queue
            // submissions are ordered, so each block reads and extends them in
            // place before the next slot's command buffer runs.
            std::vector<wgpu::Buffer> rings;
            std::vector<std::uint32_t> ring_masks; // columns - 1 (power of two)
            wgpu::Buffer rechannel_u, head_u;
            std::vector<wgpu::Buffer> layer_u;
        };
        struct ArrayGroups {
            wgpu::Buffer headacc, headout; // block-local; headout only on the last array
            wgpu::BindGroup rechannel, head;
            std::vector<wgpu::BindGroup> layers;
        };
        struct SlotGroups {
            std::vector<ArrayGroups> arrays;
            wgpu::BindGroup scale;
        };
        std::uint32_t block_size = 0;
        std::uint32_t weight_count = 0; // floats in the weight blob
        wgpu::ComputePipeline rechannel, layer, head, scale, advance;
        wgpu::Buffer weights, scale_u;
        // Device-resident stream state: [0] = sample index of the next block,
        // [1] = weight count (the shared layer kernel's weight slice), [2] =
        // block size. [0] is advanced on the GPU by the last dispatch of each
        // executed block.
        wgpu::Buffer position;
        wgpu::BindGroup advance_group;
        std::vector<Array> arrays;
        std::uint64_t last_submitted_sequence = 0;
        bool has_submitted_sequence = false;
        std::vector<SlotGroups> slots;
    };
    std::unique_ptr<WavenetPlan> wavenet;
    // A history reset submits work without borrowing an arena slot. Keep its
    // callback record with the provider through a timeout and any drain retry.
    enum class ResetStatus { Idle, Pending, Complete, Failed };
    std::atomic<ResetStatus> reset_status{ResetStatus::Idle};

    bool reset_pending() const noexcept {
        return reset_status.load(std::memory_order_acquire) == ResetStatus::Pending;
    }

    // Provider-owned A2 state. The history and parameter position are shared
    // by every slot because queue submission is ordered for one stream.
    struct A2Plan {
        struct SlotBinding {
            std::uint32_t index = 0;
            std::uint64_t generation = 0;
            Slot* physical_slot = nullptr;
            wgpu::BindGroup bind_group;
        };
        std::uint32_t block_size = 0;
        std::uint32_t channels = 0;
        std::uint32_t weight_count = 0;
        wgpu::ComputePipeline pipeline;
        wgpu::Buffer weights;
        wgpu::Buffer params;
        wgpu::Buffer history;
        std::vector<std::uint32_t> params_data;
        std::vector<SlotBinding> slots;
        std::uint64_t generation = 0;
        std::uint64_t last_submitted_sequence = 0;
        bool has_submitted_sequence = false;
        // A later block may finish first on the host, but its output depends
        // on every earlier history write. Only the oldest accepted sequence
        // can publish a terminal. Stop admission on any observed error while
        // still honoring healthy predecessors of a rejected command.
        std::optional<std::uint64_t> next_retirement;
        bool failed_predecessor = false;
        bool poisoned = false;
        // Diagnostic-only callback storage lives in the prepared plan. Its
        // address stays fixed from before enqueue through map completion.
        struct PositionMap {
            wgpu::Buffer readback;
            std::atomic<int> status{0};
        };
        std::optional<PositionMap> position_map;
    };
    std::unique_ptr<A2Plan> a2;

    // Writes and clears have no slot token. The quiescent reset must finish
    // its own fence before publishing a fresh epoch. Keep the state on the
    // provider so drain can also cover preparation rollback or a timeout.
    enum class HistoryFence { Idle, Submitted, Waiting, Complete, Failed };
    std::atomic<HistoryFence> a2_history{HistoryFence::Idle};
    // One serialized synchronous batch is reserved at initialization. Normal
    // submissions use their own slot callbacks. Neither path allocates host
    // callback storage after submitting work.
    std::shared_ptr<ErrorScopeBatch> error_scopes;
    wgpu::Future delayed_reset_scope{};

    bool a2_history_blocked() const noexcept {
        // A preparation clear may precede work on the same ordered queue.
        // A registered fence, however, must retire successfully first.
        const auto state = a2_history.load(std::memory_order_acquire);
        return state != HistoryFence::Idle && state != HistoryFence::Submitted;
    }

    void submit_a2_history(const wgpu::CommandBuffer& commands) noexcept {
        queue.Submit(1, &commands);
        // Only the dispatcher submits work, with no fence in flight.
        a2_history.store(HistoryFence::Submitted, std::memory_order_relaxed);
    }

    void fence_a2_history() noexcept {
        // Reuse a pending callback across timeouts. Only a terminal error
        // needs a new fence to prove that the queue is clear.
        const auto state = a2_history.load(std::memory_order_acquire);
        if (state != HistoryFence::Submitted && state != HistoryFence::Failed)
            return;
        a2_history.store(HistoryFence::Waiting, std::memory_order_relaxed);
        ++stats.a2_history_fences;
        queue.OnSubmittedWorkDone(
            callback_mode(),
            [](wgpu::QueueWorkDoneStatus status, wgpu::StringView, Impl* owner) {
                // Publish the terminal queue status to the drain predicate.
                owner->a2_history.store(status == wgpu::QueueWorkDoneStatus::Success
                                            ? HistoryFence::Complete
                                            : HistoryFence::Failed,
                                        std::memory_order_release);
            },
            this);
    }

    bool a2_history_settled() noexcept {
        // Acquire the callback result before releasing any provider resources.
        const auto state = a2_history.load(std::memory_order_acquire);
        if (state == HistoryFence::Idle || state == HistoryFence::Failed)
            return true;
        if (state != HistoryFence::Complete)
            return false;
        if ((options.fault == Fault::FailFirstA2HistoryFence && stats.a2_history_fences == 1) ||
            (options.fault == Fault::FailA2ResetHistoryFence && stats.a2_history_fences == 2)) {
            ++stats.fault_injections;
            a2_history.store(HistoryFence::Failed, std::memory_order_relaxed);
            return true;
        }
        ++stats.a2_history_completions;
        a2_history.store(HistoryFence::Idle, std::memory_order_relaxed);
        return true;
    }

    CompletionPolicy completion_policy = CompletionPolicy::ProcessEvents;
    bool timestamps_enabled = false;
    std::uint64_t completion_wait_ns = 0;
    std::size_t wait_any_batch_cursor = 0;
    bool wait_any_disabled = false;
    bool wait_any_fault_consumed = false;
    bool drain_fault_consumed = false;
    std::uint64_t device_owner_generation = 0;
    std::uint64_t next_a2_generation = 1;

    explicit Impl(Options value) : options(std::move(value)) {
        completion_policy = options.completion_policy;
        completion_wait_ns = options.completion_wait_ns;
        timestamps_enabled = options.enable_timestamps;
    }

    auto drain_deadline() const noexcept {
        constexpr auto cap = std::chrono::nanoseconds(kDrainLimit);
        const auto budget = options.drain_budget_ns;
        const auto limit = budget == 0 || budget > static_cast<std::uint64_t>(cap.count())
                               ? cap
                               : std::chrono::nanoseconds(budget);
        return std::chrono::steady_clock::now() + limit;
    }

    auto callback_wait(std::chrono::steady_clock::time_point deadline) noexcept {
        return DawnCallbackWait{deadline, [this] { process_events(); },
                                std::chrono::steady_clock::now,
                                [](auto wake) { std::this_thread::sleep_until(wake); }};
    }

    bool pump_until(const auto& done, std::chrono::steady_clock::time_point deadline) noexcept {
        return callback_wait(deadline).until(done);
    }

    static wgpu::CallbackMode callback_mode() noexcept {
        // AllowProcessEvents is deliberate.  Dawn native providers still
        // deliver these callbacks from ProcessEvents; WaitAny is an additional
        // wake-up policy, not a license to use arbitrary-thread callbacks.
        return wgpu::CallbackMode::AllowProcessEvents;
    }

    void process_events() noexcept {
        // The timeout fault keeps one real callback pending across reset.
        if (delayed_reset_scope.id != 0) {
            wgpu::FutureWaitInfo last{delayed_reset_scope, false};
            if (instance.WaitAny(1, &last, 0) == wgpu::WaitStatus::Success)
                delayed_reset_scope = {};
        }
        instance.ProcessEvents();
        ++stats.process_events_calls;
    }

    wgpu::WaitStatus invoke_wait_any(std::size_t count, std::uint64_t timeout_ns) noexcept {
        if (!wait_any_fault_consumed && (options.fault == Fault::SyntheticWaitAnyTimeout ||
                                         options.fault == Fault::SyntheticWaitAnyError)) {
            wait_any_fault_consumed = true;
            ++stats.fault_injections;
            return options.fault == Fault::SyntheticWaitAnyTimeout ? wgpu::WaitStatus::TimedOut
                                                                   : wgpu::WaitStatus::Error;
        }
        return instance.WaitAny(count, wait_infos.data(), timeout_ns);
    }

    bool wait_for_queue_callbacks(std::chrono::steady_clock::time_point deadline) noexcept {
        if (completion_policy == CompletionPolicy::ProcessEvents) {
            process_events();
            return true;
        }
        if (wait_any_disabled) {
            process_events();
            return true;
        }

        const auto batch_count =
            std::max<std::size_t>(1, (slots.size() + kWaitAnyBatchSize - 1) / kWaitAnyBatchSize);
        const auto starting_batch = wait_any_batch_cursor % batch_count;
        std::size_t selected_batch = starting_batch;
        std::size_t wait_count = 0;
        for (std::size_t offset = 0; offset < batch_count; ++offset) {
            const auto batch = (starting_batch + offset) % batch_count;
            const auto first_slot = batch * kWaitAnyBatchSize;
            const auto last_slot = std::min(slots.size(), first_slot + kWaitAnyBatchSize);
            wait_count = 0;
            for (auto slot_index = first_slot; slot_index < last_slot; ++slot_index) {
                const auto* slot = slots[slot_index];
                if (slot == nullptr || !slot->submission.accepted ||
                    slot->submission.queue.load(std::memory_order_acquire) != 0 ||
                    slot->submission.queue_future.id == 0)
                    continue;
                wait_infos[wait_count++] = {slot->submission.queue_future, false};
            }
            if (wait_count != 0) {
                selected_batch = batch;
                break;
            }
        }
        // A device-loss callback remains AllowProcessEvents and is flushed
        // below.  It is intentionally not included in the wait set: keeping
        // queue futures homogeneous avoids Dawn's mixed-source timed-wait
        // restriction, while the explicit ProcessEvents call still accounts
        // for loss delivery before terminal state is observed.
        if (wait_count != 0) {
            std::uint64_t timeout_ns = 0;
            if (completion_policy == CompletionPolicy::TimedWaitAny) {
                const auto now = std::chrono::steady_clock::now();
                // Dawn interprets timeoutNS == 0 as an explicit nonblocking
                // poll. A dispatcher poll therefore remains bounded.
                if (now < deadline) {
                    timeout_ns = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now)
                            .count());
                    const auto configured =
                        completion_wait_ns == 0 ? kDefaultCompletionWaitNs : completion_wait_ns;
                    timeout_ns =
                        std::min(timeout_ns, std::min(configured, kDefaultCompletionWaitNs));
                }
            }
            ++stats.wait_any_calls;
            stats.wait_any_timed_calls += static_cast<std::uint64_t>(timeout_ns != 0);
            stats.wait_any_max_futures =
                std::max(stats.wait_any_max_futures, static_cast<std::uint64_t>(wait_count));
            stats.wait_any_max_timeout_ns = std::max(stats.wait_any_max_timeout_ns, timeout_ns);
            const auto wait_started = std::chrono::steady_clock::now();
            const auto status = invoke_wait_any(wait_count, timeout_ns);
            const auto wait_elapsed =
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               std::chrono::steady_clock::now() - wait_started)
                                               .count());
            stats.wait_any_wall_ns += wait_elapsed;
            stats.wait_any_max_wall_ns = std::max(stats.wait_any_max_wall_ns, wait_elapsed);
            if (status == wgpu::WaitStatus::TimedOut) {
                ++stats.wait_any_timeouts;
            } else if (status == wgpu::WaitStatus::Error) {
                // Error is distinct from unsupported/count failure. Keep
                // servicing callbacks so a transient dispatcher error cannot
                // strand an otherwise recoverable submission.
                ++stats.wait_any_errors;
            } else if (status != wgpu::WaitStatus::Success) {
                ++stats.wait_any_unsupported;
                wait_any_disabled = true;
            }
            wait_any_batch_cursor = (selected_batch + 1) % batch_count;
        }

        // PopErrorScope and device-lost callbacks use AllowProcessEvents too.
        // Always pump once after WaitAny so a queue wake cannot be mistaken for
        // a clean submission while its validation scopes or loss callback are
        // still pending.
        process_events();
        return true;
    }

    bool pump_until_completion(const auto& done,
                               std::chrono::steady_clock::time_point deadline) noexcept {
        for (;;) {
            if (std::chrono::steady_clock::now() >= deadline)
                return false;
            if (done())
                return std::chrono::steady_clock::now() < deadline;
            if (!wait_for_queue_callbacks(deadline))
                return false;
            if (std::chrono::steady_clock::now() >= deadline)
                return false;
            if (done())
                return std::chrono::steady_clock::now() < deadline;
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                return false;
            std::this_thread::sleep_until(std::min(deadline, now + std::chrono::milliseconds(1)));
        }
    }

    // Partial failures expose only the cleanup identity. Once a slot is
    // published, retirement and submission must present the original backing.
    SlotResources lifecycle_resources(Slot& slot) const noexcept {
        SlotResources result;
        result.opaque = &slot;
        result.allocation_identity = slot.allocation_identity;
        result.storage_kind = options.storage_kind;
        if (slot.backing_published) {
            result.input = static_cast<std::byte*>(slot.input);
            result.input_size = slot.input_logical_bytes;
            result.output = static_cast<std::byte*>(slot.output);
            result.output_size = slot.output_logical_bytes;
        }
        return result;
    }

    Slot* resolve_slot(const SlotResources& resources, bool require_backing) const noexcept {
        if (!resources.opaque || !resources.allocation_identity)
            return nullptr;
        for (auto* owned : slots) {
            // Never read through the caller's pointer before proving ownership.
            if (owned != resources.opaque ||
                owned->allocation_identity != resources.allocation_identity)
                continue;
            if (require_backing && !owned->backing_published)
                return nullptr;
            const auto expected = lifecycle_resources(*owned);
            if (resources.storage_kind != expected.storage_kind ||
                resources.input != expected.input || resources.output != expected.output ||
                resources.input_size != expected.input_size ||
                resources.output_size != expected.output_size)
                return nullptr;
            return owned;
        }
        return nullptr;
    }

    static void dispose_callback(void* userdata) {
        static_cast<Disposal*>(userdata)->observed.store(true, std::memory_order_release);
    }

    [[nodiscard]] bool push_error_scopes() noexcept {
        if (error_scopes->remaining.load(std::memory_order_acquire) != 0)
            return false;
        device.PushErrorScope(wgpu::ErrorFilter::Internal);
        device.PushErrorScope(wgpu::ErrorFilter::OutOfMemory);
        device.PushErrorScope(wgpu::ErrorFilter::Validation);
        return true;
    }

    bool pop_error_scopes(std::chrono::steady_clock::time_point deadline =
                              std::chrono::steady_clock::now() + kDrainLimit,
                          wgpu::Future* hold_last = nullptr) noexcept {
        auto& batch = *error_scopes;
        batch.failed.store(false, std::memory_order_relaxed);
        batch.remaining.store(kDawnErrorScopeCount, std::memory_order_release);
        unsigned index = 0;
        const auto pop = [&](bool hold) {
            auto& pin = batch.pins[index++];
            pin = error_scopes;
            // The userdata overload uses a noncapturing function pointer.
            // Capturing lambdas can allocate inside the Dawn C++ wrapper.
            const auto future = device.PopErrorScope(
                hold ? wgpu::CallbackMode::WaitAnyOnly : callback_mode(),
                [](wgpu::PopErrorScopeStatus status, wgpu::ErrorType type, wgpu::StringView,
                   ErrorScopeBatch::Pin* userdata) {
                    auto owner = std::move(*userdata);
                    const bool success = status == wgpu::PopErrorScopeStatus::Success;
                    if (success && type == wgpu::ErrorType::Validation)
                        owner->validation_errors.fetch_add(1, std::memory_order_relaxed);
                    if (!success || type != wgpu::ErrorType::NoError)
                        owner->failed.store(true, std::memory_order_relaxed);
                    owner->remaining.fetch_sub(1, std::memory_order_acq_rel);
                },
                &pin);
            if (hold)
                *hold_last = future;
        };
        const auto pending = [&] { return batch.remaining.load(std::memory_order_acquire); };
        const bool settled =
            callback_wait(deadline).collect_error_scopes(pop, pending, hold_last != nullptr);
        return settled && !batch.failed.load(std::memory_order_relaxed);
    }

    bool initialize(std::string& reason, Availability& availability) {
        // create() catches host allocation failures before any Dawn work.
        if (options.fault == Fault::HostAllocationFailure)
            throw std::bad_alloc{};
        error_scopes = std::make_shared<ErrorScopeBatch>();
        if (!install_exact_proc_table(options.expected_dawn_revision,
                                      options.proc_table_override_for_testing, reason)) {
            availability = Availability::InvalidProvider;
            return false;
        }

        wgpu::InstanceDescriptor instance_descriptor{};
        wgpu::InstanceFeatureName instance_features[] = {
            wgpu::InstanceFeatureName::TimedWaitAny,
        };
        if (completion_policy == CompletionPolicy::TimedWaitAny) {
            instance_descriptor.requiredFeatureCount = 1;
            instance_descriptor.requiredFeatures = instance_features;
        }
#if defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER)
        instance = wgpu::CreateInstance(&instance_descriptor);
#else
        native_instance = std::make_unique<dawn::native::Instance>(
            reinterpret_cast<const WGPUInstanceDescriptor*>(&instance_descriptor));
        instance = wgpu::Instance(native_instance->Get());
#endif
        if (!instance) {
            reason = "instance_creation_failed";
            return false;
        }

        const char* unsafe_toggle[] = {"allow_unsafe_apis"};
        wgpu::DawnTogglesDescriptor adapter_toggles{};
        adapter_toggles.enabledToggleCount = 1;
        adapter_toggles.enabledToggles = unsafe_toggle;
        wgpu::RequestAdapterOptions adapter_options{};
        adapter_options.powerPreference = wgpu::PowerPreference::HighPerformance;
        adapter_options.nextInChain = &adapter_toggles;
        auto adapter_request = std::make_shared<RequestAdapter>();
        instance.RequestAdapter(&adapter_options, wgpu::CallbackMode::AllowProcessEvents,
                                [adapter_request](wgpu::RequestAdapterStatus status,
                                                  wgpu::Adapter result, wgpu::StringView) {
                                    adapter_request->status = status;
                                    if (status == wgpu::RequestAdapterStatus::Success)
                                        adapter_request->adapter = std::move(result);
                                    adapter_request->done.store(true, std::memory_order_release);
                                });
        const auto deadline = std::chrono::steady_clock::now() + kDrainLimit;
        if (!pump_until([&] { return adapter_request->done.load(std::memory_order_acquire); },
                        deadline) ||
            adapter_request->status != wgpu::RequestAdapterStatus::Success ||
            !adapter_request->adapter) {
            reason = "no_adapter";
            availability = Availability::Unsupported;
            return false;
        }
        adapter = std::move(adapter_request->adapter);
        wgpu::AdapterInfo adapter_info{};
        if (adapter.GetInfo(&adapter_info) != wgpu::Status::Success ||
            adapter_info.backendType != wgpu::BackendType::Metal ||
            adapter_info.vendorID != 0x106b) {
            reason = "apple_metal_adapter_required";
            availability = Availability::Unsupported;
            return false;
        }
        adapter_identity.name = copy_string(adapter_info.device);
        adapter_identity.backend = backend_name(adapter_info.backendType);
        adapter_identity.vendor_id = adapter_info.vendorID;
        adapter_identity.device_id = adapter_info.deviceID;
        if (!adapter.HasFeature(wgpu::FeatureName::HostMappedPointer)) {
            reason = "host_mapped_pointer_unavailable";
            availability = Availability::Unsupported;
            return false;
        }
        if (timestamps_enabled && !adapter.HasFeature(wgpu::FeatureName::TimestampQuery)) {
            reason = "timestamp_query_unavailable";
            availability = Availability::Unsupported;
            return false;
        }
        wgpu::DawnHostMappedPointerLimits host_limits{};
        wgpu::Limits limits{};
        limits.nextInChain = &host_limits;
        if (adapter.GetLimits(&limits) != wgpu::Status::Success ||
            host_limits.hostMappedPointerAlignment == 0 ||
            host_limits.hostMappedPointerAlignment == wgpu::kLimitU32Undefined ||
            host_limits.hostMappedPointerAlignment < sizeof(void*) ||
            (host_limits.hostMappedPointerAlignment &
             (host_limits.hostMappedPointerAlignment - 1)) != 0) {
            reason = "host_pointer_alignment_unavailable";
            return false;
        }
        alignment = host_limits.hostMappedPointerAlignment;

        wgpu::DawnTogglesDescriptor device_toggles{};
        device_toggles.enabledToggleCount = 1;
        device_toggles.enabledToggles = unsafe_toggle;
        const char* disabled_toggles[] = {"timestamp_quantization"};
        device_toggles.disabledToggleCount = timestamps_enabled ? 1 : 0;
        device_toggles.disabledToggles = timestamps_enabled ? disabled_toggles : nullptr;
        wgpu::FeatureName required[] = {wgpu::FeatureName::HostMappedPointer,
                                        wgpu::FeatureName::TimestampQuery};
        wgpu::DeviceDescriptor device_descriptor{};
        device_descriptor.label = "Pulp shared GPU audio P1 device";
        device_descriptor.nextInChain = &device_toggles;
        device_descriptor.requiredFeatureCount = timestamps_enabled ? 2 : 1;
        device_descriptor.requiredFeatures = required;
        device_descriptor.SetUncapturedErrorCallback(
            [](const wgpu::Device&, wgpu::ErrorType, wgpu::StringView,
               std::atomic<std::uint64_t>* generation) {
                generation->fetch_add(1, std::memory_order_release);
            },
            &uncaptured_error_generation);
        device_descriptor.SetDeviceLostCallback(
            wgpu::CallbackMode::AllowProcessEvents,
            [](const wgpu::Device&, wgpu::DeviceLostReason lost_reason, wgpu::StringView,
               Impl* self) {
                self->device_lost_callback_ns.store(
                    static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count()),
                    std::memory_order_relaxed);
                self->device_lost_reason.store(static_cast<std::uint32_t>(lost_reason),
                                               std::memory_order_relaxed);
                self->device_lost.store(true, std::memory_order_release);
                note_device_lost();
            },
            this);
        auto device_request = std::make_shared<RequestDevice>();
        adapter.RequestDevice(&device_descriptor, wgpu::CallbackMode::AllowProcessEvents,
                              [device_request](wgpu::RequestDeviceStatus status,
                                               wgpu::Device result, wgpu::StringView) {
                                  device_request->status = status;
                                  if (status == wgpu::RequestDeviceStatus::Success)
                                      device_request->device = std::move(result);
                                  device_request->done.store(true, std::memory_order_release);
                              });
        const auto device_deadline = std::chrono::steady_clock::now() + kDrainLimit;
        if (!pump_until([&] { return device_request->done.load(std::memory_order_acquire); },
                        device_deadline) ||
            device_request->status != wgpu::RequestDeviceStatus::Success ||
            !device_request->device) {
            reason = "device_creation_failed";
            return false;
        }
        device = std::move(device_request->device);
        // Read the native device behind the Dawn device itself. A similar device
        // cannot prove which one Dawn selected.
        const auto& planted = options.native_device_for_testing;
        if (planted)
            adapter_identity.device_id = planted->adapter_device_id;
        push_error_scopes();
        auto native = observe_native_metal_device(
            device.Get(), adapter_identity.name, adapter_identity.vendor_id,
            adapter_identity.device_id, planted ? planted->lookups : NativeLookupsForTesting{});
        if (!pop_error_scopes())
            native = {};
        if (!native_runtime_allows_adapter(native, adapter_identity.name, adapter_identity.backend,
                                           adapter_identity.vendor_id,
                                           adapter_identity.device_id)) {
            reason = "native_runtime_identity_mismatch";
            return false;
        }
        if (native.authenticated) {
            adapter_identity.native_runtime_name = native.name;
            adapter_identity.native_runtime_backend = native.backend;
            adapter_identity.native_runtime_revision = native.revision;
            adapter_identity.native_runtime_registry_id = native.registry_id;
            adapter_identity.native_runtime_device_id = native.device_id;
        }
        queue = device.GetQueue();

        constexpr auto good_shader = R"wgsl(
@group(0) @binding(0) var<storage, read> input_data : array<f32>;
@group(0) @binding(1) var<storage, read_write> output_data : array<f32>;
@compute @workgroup_size(64)
fn main(@builtin(global_invocation_id) gid : vec3u) {
    if (gid.x < arrayLength(&input_data) && gid.x < arrayLength(&output_data)) {
        output_data[gid.x] = input_data[gid.x] * 1.75 + 0.25;
    }
}
)wgsl";
        constexpr auto wrong_shader = R"wgsl(
@group(0) @binding(0) var<storage, read> input_data : array<f32>;
@group(0) @binding(1) var<storage, read_write> output_data : array<f32>;
@compute @workgroup_size(64)
fn main(@builtin(global_invocation_id) gid : vec3u) {
    if (gid.x < arrayLength(&input_data) && gid.x < arrayLength(&output_data)) {
        output_data[gid.x] = input_data[gid.x] * 1.75 + 0.5;
    }
}
)wgsl";
        wgpu::ShaderSourceWGSL source{};
        source.code = options.fault == Fault::WrongOutput ? wrong_shader : good_shader;
        wgpu::ShaderModuleDescriptor shader_descriptor{};
        shader_descriptor.nextInChain = &source;
        if (!push_error_scopes()) {
            reason = "pipeline_scope_storage_unavailable";
            return false;
        }
        const auto module = device.CreateShaderModule(&shader_descriptor);
        wgpu::ComputePipelineDescriptor pipeline_descriptor{};
        pipeline_descriptor.compute.module = module;
        pipeline_descriptor.compute.entryPoint = "main";
        pipeline = device.CreateComputePipeline(&pipeline_descriptor);
        if (!pop_error_scopes() || !module || !pipeline) {
            reason = "pipeline_creation_failed";
            return false;
        }
        accepting = true;
        availability = Availability::Ready;
        return true;
    }

    void refresh(Slot& slot, bool physically_drained,
                 std::chrono::steady_clock::time_point deadline =
                     std::chrono::steady_clock::time_point::max()) noexcept {
        auto& submission = slot.submission;
        if (!submission.accepted)
            return;
        const auto queue_value = submission.queue.load(std::memory_order_acquire);
        if (!submission.queue_consumed && queue_value != 0) {
            const auto result = queue_value == 1   ? DawnSubmissionTracker::QueueResult::Success
                                : queue_value == 2 ? DawnSubmissionTracker::QueueResult::Cancelled
                                                   : DawnSubmissionTracker::QueueResult::Error;
            submission.tracker.record_queue(submission.generation, result);
            submission.queue_consumed = true;
            submission.queue_future = {};
        }
        const auto scope_value = submission.scope.load(std::memory_order_acquire);
        if (!submission.scope_consumed && scope_value != 0) {
            submission.tracker.record_scope(submission.generation,
                                            scope_value == 1
                                                ? DawnSubmissionTracker::ScopeResult::Clean
                                                : DawnSubmissionTracker::ScopeResult::Error);
            submission.scope_consumed = true;
            for (auto& future : submission.scope_futures)
                future = {};
        }
        const auto readback = submission.readback.load(std::memory_order_acquire);
        auto* stream = submission.a2_block ? a2.get() : nullptr;
        if (stream) {
            // Observe errors immediately even on out-of-order callback
            // delivery. Readback cancellation can precede queue registration.
            if (queue_value > 1 || scope_value > 1 || readback > 1 ||
                submission.scope_error.load(std::memory_order_acquire))
                stream->poisoned = true;
            if (stream->next_retirement != submission.token.stream_sequence ||
                (stream->failed_predecessor && !physically_drained))
                return;
        }
        const bool invalid_history = stream && stream->failed_predecessor;
        if (options.storage_kind == StorageKind::Staged && !submission.readback_consumed) {
            if (readback == 0 || queue_value == 0 || scope_value == 0)
                return;
            auto result = readback == 2 || slot.retired
                              ? DawnSubmissionTracker::ReadbackResult::Cancelled
                              : DawnSubmissionTracker::ReadbackResult::Error;
            // Map success can precede owner consumption. Retirement invalidates
            // the mapped handle even when the retained callback says success.
            if (readback == 1 && !slot.retired && slot.readback_buffer) {
                const auto* mapped =
                    slot.readback_buffer.GetConstMappedRange(0, slot.output_logical_bytes);
                if (mapped && !invalid_history && queue_value == 1 && scope_value == 1 &&
                    !device_lost.load(std::memory_order_acquire) && !native_device_lost(device)) {
                    std::memcpy(slot.output, mapped, slot.output_logical_bytes);
                    result = DawnSubmissionTracker::ReadbackResult::Success;
                }
                slot.readback_buffer.Unmap();
            }
            submission.tracker.record_readback(submission.generation, result);
            if (submission.a2_block && a2 &&
                result != DawnSubmissionTracker::ReadbackResult::Success)
                a2->poisoned = true;
            submission.readback_consumed = true;
            submission.readback_future = {};
        }
        if (timestamps_enabled && !submission.timestamp_consumed) {
            const auto timestamp_value = submission.timestamp.load(std::memory_order_acquire);
            if (timestamp_value == 0)
                return;
            if (timestamp_value == 1 && slot.timestamp_readback) {
                const auto* mapped = static_cast<const std::uint64_t*>(
                    slot.timestamp_readback.GetConstMappedRange(0, 2u * sizeof(std::uint64_t)));
                if (mapped && queue_value == 1 && scope_value == 1 && mapped[1] >= mapped[0] &&
                    mapped[1] != mapped[0] && !device_lost.load(std::memory_order_acquire) &&
                    !native_device_lost(device)) {
                    submission.timestamp_elapsed_ns = mapped[1] - mapped[0];
                    submission.timestamp_available = true;
                    ++stats.timestamp_samples;
                } else {
                    ++stats.timestamp_failures;
                }
                slot.timestamp_readback.Unmap();
            } else {
                ++stats.timestamp_failures;
            }
            submission.timestamp_consumed = true;
            submission.timestamp_future = {};
        }
        if (!submission.pending_terminal) {
            // Every provider operation is enclosed by validation, OOM, and
            // internal error scopes. A clean set of PopErrorScope callbacks
            // therefore rules out a later uncaptured callback for this
            // submission; the generation below covers genuinely out-of-scope
            // device errors. native_device_lost closes callback-delivery lag
            // for the native loss state, where it can be read, before readable
            // success is published.
            const auto terminal = submission.tracker.observe(
                submission.generation,
                {.uncaptured_error_generation =
                     uncaptured_error_generation.load(std::memory_order_acquire),
                 .device_lost =
                     device_lost.load(std::memory_order_acquire) || native_device_lost(device),
                 .physically_drained = physically_drained});
            if (terminal) {
                submission.pending_terminal =
                    !invalid_history && *terminal == DawnSubmissionTracker::Terminal::RetiredSuccess
                        ? SharedIoTerminalStatus::RetiredSuccess
                        : SharedIoTerminalStatus::RetiredFailed;
            }
        }
        if (submission.pending_terminal) {
            // An inbox retry can outlive the original observation. Never
            // publish cached success after the device has since failed.
            if (*submission.pending_terminal == SharedIoTerminalStatus::RetiredSuccess &&
                (device_destroyed || device_lost.load(std::memory_order_acquire) ||
                 native_device_lost(device) ||
                 uncaptured_error_generation.load(std::memory_order_acquire) != 0)) {
                if (stream)
                    stream->poisoned = true;
                if (!physically_drained)
                    return;
                submission.pending_terminal = SharedIoTerminalStatus::RetiredFailed;
            }
            if (options.fault == Fault::HoldTerminalBusy && !submission.held_busy_released) {
                if (!submission.held_busy_claim) {
                    auto attempt = submission.inbox->try_claim(submission.token.slot);
                    submission.held_busy_claim = attempt.claim;
                    if (submission.held_busy_claim &&
                        submission.inbox->push(submission.token, *submission.pending_terminal) ==
                            SharedIoTerminalInbox::PushResult::Busy) {
                        ++stats.terminal_busy_retries;
                    }
                    return;
                }
                auto stale = submission.token;
                ++stale.slot_generation;
                submission.inbox->finish_claim(*submission.held_busy_claim, stale,
                                               *submission.pending_terminal);
                submission.held_busy_claim.reset();
                submission.held_busy_released = true;
            }
            // A physical drain owns one cumulative budget. If consuming the
            // callbacks used it up, retain this credit for a later retry.
            if (deadline != std::chrono::steady_clock::time_point::max() &&
                std::chrono::steady_clock::now() >= deadline)
                return;
            const auto result =
                submission.inbox->push(submission.token, *submission.pending_terminal);
            if (result == SharedIoTerminalInbox::PushResult::Accepted) {
                if (stream) {
                    if (*submission.pending_terminal == SharedIoTerminalStatus::RetiredFailed)
                        stream->failed_predecessor = stream->poisoned = true;
                    // Advance only once the consumer owns this exact credit.
                    // A busy or rejected inbox must retain the original cursor.
                    const auto sequence = submission.token.stream_sequence;
                    if (sequence == stream->last_submitted_sequence)
                        stream->next_retirement.reset();
                    else
                        stream->next_retirement = sequence + 1;
                }
                if (*submission.pending_terminal == SharedIoTerminalStatus::RetiredSuccess)
                    ++stats.retired_success;
                else {
                    ++stats.retired_failure;
                    reusable = false;
                }
                submission.accepted = false;
                submission.pending_terminal.reset();
                submission.inbox.reset();
            } else if (result == SharedIoTerminalInbox::PushResult::Busy) {
                ++stats.terminal_busy_retries;
            } else if (result == SharedIoTerminalInbox::PushResult::Rejected) {
                // An accepted submission owns an exact terminal obligation.
                // Rejection is an invariant failure, not retirement evidence;
                // retain all callback state and make the provider non-reusable.
                reusable = false;
            }
        }
    }

    Options options;
    // Device callbacks retain these addresses. Declare them before every Dawn
    // owner so reverse member destruction releases the device first.
    std::atomic<std::uint64_t> uncaptured_error_generation{0};
    std::atomic<bool> device_lost{false};
    std::atomic<std::uint64_t> device_lost_callback_ns{0};
    std::atomic<std::uint32_t> device_lost_reason{0};
#if !defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER)
    std::unique_ptr<dawn::native::Instance> native_instance;
#endif
    wgpu::Instance instance;
    wgpu::Adapter adapter;
    wgpu::Device device;
    wgpu::Queue queue;
    wgpu::ComputePipeline pipeline;
    std::uint32_t alignment = 0;
    std::vector<Slot*> slots;
    // A same-index replacement can reuse the old allocation addresses. Its
    // capability must still be distinct for the lifetime of this provider.
    std::uint64_t last_slot_generation = 0;
    // Keep the dispatcher wait path allocation-free. Dawn's timed wait limit
    // is 64 futures, so larger arenas are serviced in bounded batches.
    std::array<wgpu::FutureWaitInfo, kWaitAnyBatchSize> wait_infos{};
    bool accepting = false;
    bool reusable = true;
    bool device_destroyed = false;
    bool refusal_consumed = false;
    Stats stats;
    AdapterIdentity adapter_identity;
    std::shared_ptr<const void> lifetime = std::make_shared<int>(0);
    // False once the provider is being destroyed. Programs hold it, so it must
    // not share ownership with the slot token above. Control thread only.
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
};

class DawnSharedIoConvolutionProgram final : public SharedIoPreparedProgram {
  public:
    DawnSharedIoConvolutionProgram(DawnSharedIoProvider& provider,
                                   const SharedIoConvolutionProgramSpec& spec)
        : provider_(&provider), alive_(provider.alive()), fft_size_(spec.fft_size),
          channels_(spec.channels), logical_frames_(spec.logical_frames),
          ir_length_(spec.ir_length), spectral_hop_(spec.spectral_hop),
          spectral_per_hop_gains_(spec.spectral_per_hop_gains),
          normalized_ir_spectrum_(spec.normalized_ir_spectrum.begin(),
                                  spec.normalized_ir_spectrum.end()) {}

    bool prepare(SharedIoArenaProvider& provider,
                 std::span<const SlotBufferHandle> slots) noexcept override {
        if (&provider != live_provider() || prepared_ || slots.empty())
            return false;
        for (const auto& slot : slots) {
            if (slot.provider != provider_ || !provider_->validate_slot_buffers(slot))
                return false;
        }
        const SharedIoConvolutionProgramSpec spec{
            .fft_size = fft_size_,
            .channels = channels_,
            .logical_frames = logical_frames_,
            .ir_length = ir_length_,
            .normalized_ir_spectrum = normalized_ir_spectrum_,
            .spectral_hop = spectral_hop_,
            .spectral_per_hop_gains = spectral_per_hop_gains_,
        };
        prepared_ = provider_->prepare_convolution_program(spec);
        return prepared_;
    }

    bool submit(SharedIoArenaProvider& provider, const SlotResources& resources, SlotToken token,
                std::shared_ptr<SharedIoTerminalInbox> terminal_inbox) noexcept override {
        return prepared_ && &provider == live_provider() &&
               provider_->submit_convolution_program(resources, token, std::move(terminal_inbox));
    }

    bool reprime_when_quiescent() noexcept override {
        // The WOLA state and overlap-add history need a complete device-side
        // reset. Until that reset exists, exposing a fresh epoch would retain
        // the prior stream's spectral history under sequence zero.
        return spectral_hop_ == 0;
    }

    bool release() noexcept override {
        if (!prepared_)
            return true;
        if (live_provider() != nullptr && !provider_->release_convolution_program())
            return false;
        prepared_ = false;
        return true;
    }

  private:
    // Null once the provider that made this program is gone.
    DawnSharedIoProvider* live_provider() const noexcept {
        return alive_ && *alive_ ? provider_ : nullptr;
    }

    DawnSharedIoProvider* provider_ = nullptr;
    std::shared_ptr<const bool> alive_;
    std::uint32_t fft_size_ = 0;
    std::uint32_t channels_ = 0;
    std::uint32_t logical_frames_ = 0;
    std::uint32_t ir_length_ = 0;
    std::uint32_t spectral_hop_ = 0;
    bool spectral_per_hop_gains_ = false;
    std::vector<float> normalized_ir_spectrum_;
    bool prepared_ = false;
};

DawnSharedIoProvider::DawnSharedIoProvider(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)), calibration_identity_(provider_identity()) {}

bool DawnSharedIoProvider::teardown_needs_drain() const noexcept {
    // Resets, scope batches and position reads own callbacks without a slot.
    return impl_ &&
           (!impl_->slots.empty() || impl_->reset_pending() ||
            impl_->error_scopes->remaining.load(std::memory_order_acquire) != 0 ||
            impl_->a2_history.load(std::memory_order_acquire) != Impl::HistoryFence::Idle ||
            (impl_->a2 && impl_->a2->position_map));
}

DawnSharedIoProvider::~DawnSharedIoProvider() {
    if (impl_)
        *impl_->alive = false;
    if (!teardown_needs_drain())
        return;
    if (!drain()) {
        // A failed terminal barrier cannot justify destroying callback userdata.
        // Leak the complete provider state, including Dawn owners and imported
        // pages, rather than permit a late callback or GPU access to hit freed
        // storage. The arena contract makes this an invariant-failure fallback.
        impl_.release();
        return;
    }
    if (!release_convolution_program()) {
        impl_.release();
        return;
    }
    if (!release_wavenet_program()) {
        impl_.release();
        return;
    }
    if (!release_a2_program()) {
        impl_.release();
        return;
    }
    for (auto* slot : impl_->slots) {
        auto resources = impl_->lifecycle_resources(*slot);
        retire_slot(resources);
    }
    if (!drain()) {
        impl_.release();
        return;
    }
    while (!impl_->slots.empty()) {
        auto resources = impl_->lifecycle_resources(*impl_->slots.back());
        destroy_slot(resources);
        if (resources.opaque != nullptr) {
            impl_.release();
            return;
        }
    }
}

DawnSharedIoProvider::CreateResult DawnSharedIoProvider::create(const Options& options) noexcept {
    CreateResult result;
    if (options.storage_kind != StorageKind::ImportedHostPointer &&
        options.storage_kind != StorageKind::Staged) {
        result.reason = "invalid_storage_kind";
        return result;
    }
    if (options.completion_wait_ns > kMaxCompletionWaitNs) {
        result.availability = Availability::Failed;
        result.reason = "completion_wait_ns_out_of_range";
        return result;
    }
    if (options.enable_timestamps && options.storage_kind == StorageKind::ImportedHostPointer) {
        result.availability = Availability::Unsupported;
        result.reason = "timestamps_require_staged_storage";
        return result;
    }
    // A forced process creates no device, as on a machine without one.
    if (const auto forced = acquisition_blocked(); forced != GpuAudioUnavailableReason::None) {
        result.availability = Availability::Unsupported;
        result.reason = forced == GpuAudioUnavailableReason::ForcedSoftware ? "forced_software"
                                                                            : "forced_unavailable";
        return result;
    }
    try {
        auto impl = std::make_unique<Impl>(options);
        if (!impl->initialize(result.reason, result.availability))
            return result;
        static std::atomic<std::uint64_t> next_device_owner{1};
        auto generation = next_device_owner.load(std::memory_order_relaxed);
        while (generation != std::numeric_limits<std::uint64_t>::max() &&
               !next_device_owner.compare_exchange_weak(generation, generation + 1,
                                                        std::memory_order_relaxed)) {
        }
        if (generation == std::numeric_limits<std::uint64_t>::max()) {
            result.availability = Availability::Failed;
            result.reason = "device_owner_generation_exhausted";
            return result;
        }
        impl->device_owner_generation = generation;
        result.provider =
            std::unique_ptr<DawnSharedIoProvider>(new DawnSharedIoProvider(std::move(impl)));
    } catch (const std::bad_alloc&) {
        // Even constructing a diagnostic string may require another allocation.
        result.availability = Availability::Failed;
        result.reason.clear();
    } catch (...) {
        result.availability = Availability::Failed;
        result.reason = "provider_initialization_exception";
    }
    return result;
}

std::unique_ptr<SharedIoPreparedProgram> DawnSharedIoProvider::make_convolution_program(
    const SharedIoConvolutionProgramSpec& spec) noexcept {
    try {
        return std::make_unique<DawnSharedIoConvolutionProgram>(*this, spec);
    } catch (...) {
        return {};
    }
}

std::unique_ptr<SharedIoPreparedProgram>
DawnSharedIoProvider::make_wavenet_program(const WavenetProgramSpec& spec) noexcept {
    // The submit token currently carries no stream-instance identity. Refuse
    // multi-instance plans rather than risking causal-history aliasing.
    if (spec.stream_instances != 1)
        return {};
    try {
        return DawnSharedIoWavenetProgram::create(*this, spec);
    } catch (...) {
        return {};
    }
}

std::unique_ptr<SharedIoPreparedProgram>
DawnSharedIoProvider::make_a2_program(const A2ProgramSpec& spec) noexcept {
    try {
        return DawnSharedIoA2Program::create(*this, spec);
    } catch (...) {
        return {};
    }
}

DawnSharedIoConvolutionSessionCreateResult create_dawn_shared_io_convolution_session(
    const DawnSharedIoConvolutionSessionOptions& options) noexcept {
    DawnSharedIoConvolutionSessionCreateResult result;
    try {
        auto created = DawnSharedIoProvider::create(options.provider);
        result.availability = created.availability;
        if (!created.provider) {
            result.reason = DawnSharedIoConvolutionSessionCreateResult::Reason::ProviderUnavailable;
            return result;
        }

        const auto& config = options.session.pipeline;
        auto program = created.provider->make_convolution_program(
            {.fft_size = config.fft_size,
             .channels = config.channels,
             .logical_frames = config.block_size,
             .ir_length = config.ir_length,
             .normalized_ir_spectrum = options.normalized_ir_spectrum});
        if (!program) {
            result.availability = DawnSharedIoProvider::Availability::Failed;
            result.reason =
                DawnSharedIoConvolutionSessionCreateResult::Reason::ProgramConstructionFailed;
            return result;
        }

        auto session = std::make_unique<SharedIoConvolutionSession>();
        if (!session->prepare({std::move(created.provider), std::move(program)}, options.session)) {
            // Preparation can retain a physically live arena after an
            // unproven drain. Return that owner so the caller can retry its
            // cleanup barrier; destroying it here would violate the provider
            // lifetime transaction.
            result.session = std::move(session);
            result.availability = DawnSharedIoProvider::Availability::Failed;
            result.reason =
                DawnSharedIoConvolutionSessionCreateResult::Reason::SessionPreparationFailed;
            return result;
        }
        result.session = std::move(session);
        result.availability = DawnSharedIoProvider::Availability::Ready;
        result.reason = DawnSharedIoConvolutionSessionCreateResult::Reason::Ready;
    } catch (...) {
        result.availability = DawnSharedIoProvider::Availability::Failed;
        result.reason = DawnSharedIoConvolutionSessionCreateResult::Reason::ConstructionException;
    }
    return result;
}

bool DawnSharedIoProvider::create_slot(std::uint32_t slot_index, std::size_t input_bytes,
                                       std::size_t output_bytes,
                                       SlotResources& resources) noexcept {
    if (!impl_ || !impl_->accepting || input_bytes == 0 || output_bytes == 0 ||
        input_bytes % sizeof(float) != 0 || output_bytes % sizeof(float) != 0) {
        return false;
    }
    for (const auto* existing : impl_->slots)
        if (existing != nullptr && existing->index == slot_index)
            return false;
    const auto consume_refusal = [&](Fault fault) {
        if (impl_->options.fault != fault || impl_->options.fault_slot != slot_index ||
            impl_->refusal_consumed) {
            return false;
        }
        impl_->refusal_consumed = true;
        return true;
    };
    if (consume_refusal(Fault::RefuseAllocation))
        return false;
    const bool imported = impl_->options.storage_kind == StorageKind::ImportedHostPointer;
    resources.storage_kind = impl_->options.storage_kind;
    auto slot = std::unique_ptr<Impl::Slot>(new (std::nothrow) Impl::Slot);
    if (!slot)
        return false;
    if (impl_->last_slot_generation == std::numeric_limits<std::uint64_t>::max())
        return false;
    slot->handle_generation = ++impl_->last_slot_generation;
    slot->allocation_identity = next_shared_io_allocation_identity();
    if (slot->allocation_identity == 0)
        return false;
    resources.allocation_identity = slot->allocation_identity;
    slot->index = slot_index;
    const auto rounded_input = round_up(input_bytes, impl_->alignment);
    const auto rounded_output = round_up(output_bytes, impl_->alignment);
    if (!rounded_input || !rounded_output)
        return false;
    slot->input_bytes = *rounded_input;
    slot->output_bytes = *rounded_output;
    slot->input_logical_bytes = input_bytes;
    slot->output_logical_bytes = output_bytes;
    if (posix_memalign(&slot->input, impl_->alignment, slot->input_bytes) != 0)
        return false;
    ++impl_->stats.allocations;
    resources.input_lifecycle.allocated = true;
    try {
        // Register the slot before the second host allocation so every
        // partial allocation has the same ownership proof as a complete slot.
        impl_->slots.push_back(slot.get());
    } catch (...) {
        std::free(slot->input);
        resources = {};
        return false;
    }
    if (posix_memalign(&slot->output, impl_->alignment, slot->output_bytes) != 0) {
        resources.opaque = slot.release();
        ++impl_->stats.slots_created;
        return false;
    }
    ++impl_->stats.allocations;
    std::memset(slot->input, 0, slot->input_bytes);
    std::memset(slot->output, 0, slot->output_bytes);
    resources.output_lifecycle.allocated = true;
    wgpu::BufferHostMappedPointer input_host{};
    input_host.pointer = slot->input;
    input_host.disposeCallback = Impl::dispose_callback;
    input_host.userdata = &slot->input_disposal;
    const bool native_input_oom = consume_refusal(Fault::NativeInputOom);
    impl_->stats.fault_injections += static_cast<std::uint64_t>(native_input_oom);
    wgpu::BufferDescriptor input_descriptor{};
    input_descriptor.label = "Pulp P1 shared input";
    wgpu::DawnFakeBufferOOMForTesting input_oom{};
    input_oom.fakeOOMAtDevice = true;
    input_host.nextInChain = native_input_oom ? &input_oom : nullptr;
    input_descriptor.nextInChain = imported ? static_cast<const wgpu::ChainedStruct*>(&input_host)
                                   : native_input_oom ? &input_oom
                                                      : nullptr;
    input_descriptor.size = slot->input_bytes;
    input_descriptor.usage =
        wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopySrc | wgpu::BufferUsage::CopyDst;
    if (!consume_refusal(Fault::RefuseInputImport) && impl_->push_error_scopes()) {
        resources.input_lifecycle.import_attempted = imported;
        impl_->stats.import_attempts += static_cast<std::uint64_t>(imported);
        slot->input_disposal_expected = imported && !native_input_oom;
        slot->input_buffer = impl_->device.CreateBuffer(&input_descriptor);
        if (!impl_->pop_error_scopes())
            slot->input_buffer = nullptr;
    }
    resources.input_lifecycle.import_succeeded = imported && bool(slot->input_buffer);
    if (resources.input_lifecycle.import_succeeded)
        ++impl_->stats.import_successes;
    if (!slot->input_buffer) {
        resources.opaque = slot.release();
        ++impl_->stats.slots_created;
        return false;
    }

    wgpu::BufferHostMappedPointer output_host{};
    output_host.pointer = slot->output;
    output_host.disposeCallback = Impl::dispose_callback;
    output_host.userdata = &slot->output_disposal;
    const bool native_output_oom = consume_refusal(Fault::NativeOutputOom);
    impl_->stats.fault_injections += static_cast<std::uint64_t>(native_output_oom);
    wgpu::BufferDescriptor output_descriptor{};
    output_descriptor.label = "Pulp P1 shared output";
    wgpu::DawnFakeBufferOOMForTesting output_oom{};
    output_oom.fakeOOMAtDevice = true;
    output_host.nextInChain = native_output_oom ? &output_oom : nullptr;
    output_descriptor.nextInChain = imported ? static_cast<const wgpu::ChainedStruct*>(&output_host)
                                    : native_output_oom ? &output_oom
                                                        : nullptr;
    output_descriptor.size = slot->output_bytes;
    output_descriptor.usage =
        wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopySrc | wgpu::BufferUsage::CopyDst;
    if (!consume_refusal(Fault::RefuseOutputImport) && impl_->push_error_scopes()) {
        resources.output_lifecycle.import_attempted = imported;
        impl_->stats.import_attempts += static_cast<std::uint64_t>(imported);
        slot->output_disposal_expected = imported && !native_output_oom;
        slot->output_buffer = impl_->device.CreateBuffer(&output_descriptor);
        if (!impl_->pop_error_scopes())
            slot->output_buffer = nullptr;
    }
    resources.output_lifecycle.import_succeeded = imported && bool(slot->output_buffer);
    if (resources.output_lifecycle.import_succeeded)
        ++impl_->stats.import_successes;
    if (!slot->output_buffer) {
        resources.opaque = slot.release();
        ++impl_->stats.slots_created;
        return false;
    }

    if (!imported) {
        wgpu::BufferDescriptor descriptor{};
        descriptor.label = "Pulp matched staged readback";
        descriptor.size = slot->output_bytes;
        descriptor.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst;
        if (!impl_->push_error_scopes()) {
            resources.opaque = slot.release();
            ++impl_->stats.slots_created;
            return false;
        }
        slot->readback_buffer = impl_->device.CreateBuffer(&descriptor);
        if (!impl_->pop_error_scopes() || !slot->readback_buffer) {
            resources.opaque = slot.release();
            ++impl_->stats.slots_created;
            return false;
        }
    }
    if (impl_->timestamps_enabled) {
        wgpu::QuerySetDescriptor query_descriptor{};
        query_descriptor.label = "Pulp shared GPU audio timestamps";
        query_descriptor.type = wgpu::QueryType::Timestamp;
        query_descriptor.count = 2;
        wgpu::BufferDescriptor resolve_descriptor{};
        resolve_descriptor.label = "Pulp shared GPU audio timestamp resolve";
        resolve_descriptor.size = 2u * sizeof(std::uint64_t);
        resolve_descriptor.usage = wgpu::BufferUsage::QueryResolve | wgpu::BufferUsage::CopySrc;
        wgpu::BufferDescriptor readback_descriptor{};
        readback_descriptor.label = "Pulp shared GPU audio timestamp readback";
        readback_descriptor.size = 2u * sizeof(std::uint64_t);
        readback_descriptor.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead;
        if (!impl_->push_error_scopes()) {
            resources.opaque = slot.release();
            ++impl_->stats.slots_created;
            return false;
        }
        slot->timestamp_queries = impl_->device.CreateQuerySet(&query_descriptor);
        slot->timestamp_resolve = impl_->device.CreateBuffer(&resolve_descriptor);
        slot->timestamp_readback = impl_->device.CreateBuffer(&readback_descriptor);
        if (!impl_->pop_error_scopes() || !slot->timestamp_queries || !slot->timestamp_resolve ||
            !slot->timestamp_readback) {
            resources.opaque = slot.release();
            ++impl_->stats.slots_created;
            return false;
        }
    }
    wgpu::BindGroupEntry entries[2]{};
    entries[0].binding = 0;
    entries[0].buffer = slot->input_buffer;
    entries[0].size = slot->input_logical_bytes;
    entries[1].binding = 1;
    entries[1].buffer = slot->output_buffer;
    entries[1].size = slot->output_logical_bytes;
    wgpu::BindGroupDescriptor bind_group_descriptor{};
    bind_group_descriptor.layout = impl_->pipeline.GetBindGroupLayout(0);
    bind_group_descriptor.entryCount = 2;
    bind_group_descriptor.entries = entries;
    if (!impl_->push_error_scopes()) {
        resources.opaque = slot.release();
        ++impl_->stats.slots_created;
        return false;
    }
    slot->bind_group = impl_->device.CreateBindGroup(&bind_group_descriptor);
    if (!impl_->pop_error_scopes() || !slot->bind_group) {
        resources.opaque = slot.release();
        ++impl_->stats.slots_created;
        return false;
    }

    slot->backing_published = true;
    resources.input = static_cast<std::byte*>(slot->input);
    resources.input_size = input_bytes;
    resources.output = static_cast<std::byte*>(slot->output);
    resources.output_size = output_bytes;
    resources.opaque = slot.get();
    ++impl_->stats.slots_created;
    slot.release();
    return true;
}

void DawnSharedIoProvider::retire_slot(SlotResources& resources) noexcept {
    auto* slot = impl_ ? impl_->resolve_slot(resources, false) : nullptr;
    if (!slot || slot->retired)
        return;
    slot->retired = true;
    slot->handle_generation = 0;
    slot->bind_group = nullptr;
    if (slot->input_buffer) {
        slot->input_buffer.Destroy();
        slot->input_buffer = nullptr;
    }
    if (slot->output_buffer) {
        slot->output_buffer.Destroy();
        slot->output_buffer = nullptr;
    }
    if (slot->readback_buffer) {
        slot->readback_buffer.Destroy();
        slot->readback_buffer = nullptr;
    }
    if (slot->timestamp_readback) {
        slot->timestamp_readback.Destroy();
        slot->timestamp_readback = nullptr;
    }
    if (slot->timestamp_resolve) {
        slot->timestamp_resolve.Destroy();
        slot->timestamp_resolve = nullptr;
    }
    if (slot->timestamp_queries) {
        slot->timestamp_queries.Destroy();
        slot->timestamp_queries = nullptr;
    }
}

void DawnSharedIoProvider::destroy_slot(SlotResources& resources) noexcept {
    auto* slot = impl_ ? impl_->resolve_slot(resources, false) : nullptr;
    if (!slot)
        return;
    resources.input_lifecycle.dispose_observed =
        slot->input_disposal.observed.load(std::memory_order_acquire);
    resources.output_lifecycle.dispose_observed =
        slot->output_disposal.observed.load(std::memory_order_acquire);
    const bool input_safe =
        !slot->input_disposal_expected || resources.input_lifecycle.dispose_observed;
    const bool output_safe =
        !slot->output_disposal_expected || resources.output_lifecycle.dispose_observed;
    if (!slot->retired || slot->submission.accepted || !input_safe || !output_safe)
        return;
    impl_->stats.disposals_observed +=
        static_cast<std::uint64_t>(resources.input_lifecycle.dispose_observed) +
        static_cast<std::uint64_t>(resources.output_lifecycle.dispose_observed);
    impl_->stats.host_frees += static_cast<std::uint64_t>(slot->input != nullptr) +
                               static_cast<std::uint64_t>(slot->output != nullptr);
    std::free(slot->input);
    std::free(slot->output);
    resources.input_lifecycle.host_freed = true;
    resources.output_lifecycle.host_freed = true;
    std::erase(impl_->slots, slot);
    delete slot;
    ++impl_->stats.slots_destroyed;
    resources = {};
    if (impl_->slots.empty() && impl_->reusable && !impl_->device_destroyed)
        impl_->accepting = true;
}

bool DawnSharedIoProvider::acquire_slot_buffers(const SlotResources& resources,
                                                SlotBufferHandle& handle) const noexcept {
    auto* slot = impl_ ? impl_->resolve_slot(resources, true) : nullptr;
    if (!slot || slot->retired || !slot->input_buffer || !slot->output_buffer)
        return false;
    handle = {};
    handle.provider = this;
    handle.device = &impl_->device;
    handle.input_buffer = &slot->input_buffer;
    handle.output_buffer = &slot->output_buffer;
    handle.slot = slot->index;
    handle.generation = slot->handle_generation;
    handle.lifetime = impl_->lifetime;
    return true;
}

bool DawnSharedIoProvider::validate_slot_buffers(const SlotBufferHandle& handle) const noexcept {
    if (!impl_ || handle.provider != this || handle.device != &impl_->device ||
        handle.lifetime.expired() || handle.lifetime.lock() != impl_->lifetime)
        return false;
    for (const auto* slot : impl_->slots) {
        if (slot->index == handle.slot && !slot->retired &&
            handle.input_buffer == &slot->input_buffer &&
            handle.output_buffer == &slot->output_buffer &&
            handle.generation == slot->handle_generation)
            return true;
    }
    return false;
}

bool DawnSharedIoProvider::prepare_convolution_program(
    const SharedIoConvolutionProgramSpec& spec) noexcept {
    if (!impl_ || !impl_->accepting || impl_->convolution || spec.fft_size < 2 ||
        (spec.fft_size & (spec.fft_size - 1)) != 0 || spec.channels == 0 ||
        spec.logical_frames == 0 || spec.ir_length == 0 ||
        std::uint64_t(spec.logical_frames) + spec.ir_length - 1u > spec.fft_size ||
        spec.normalized_ir_spectrum.size() != spec.fft_size * 2u) {
        return false;
    }
    if (spec.spectral_per_hop_gains && !spec.spectral_hop)
        return false;
    if (spec.spectral_hop &&
        (spec.spectral_hop > spec.fft_size / 2 || spec.fft_size % spec.spectral_hop != 0))
        return false;
    const auto bytes64 = std::uint64_t(spec.fft_size) * spec.channels * 2u * sizeof(float);
    if (bytes64 > std::numeric_limits<std::uint32_t>::max())
        return false;
    for (const auto* slot : impl_->slots) {
        if (slot == nullptr || slot->retired || slot->index >= impl_->slots.size() ||
            slot->input_logical_bytes < bytes64 + (spec.spectral_hop ? 24u : 0u) +
                                            (spec.spectral_per_hop_gains
                                                 ? (spec.fft_size / 2u + 1u) * sizeof(float)
                                                 : 0u) ||
            slot->output_logical_bytes < bytes64) {
            return false;
        }
    }

    bool error_scopes_pushed = false;
    try {
        auto plan = std::make_unique<Impl::ConvolutionPlan>();
        plan->fft_size = spec.fft_size;
        plan->spectral_hop = spec.spectral_hop;
        plan->channels = spec.channels;
        plan->logical_frames = spec.logical_frames;
        plan->bytes = static_cast<std::size_t>(bytes64);
        for (auto size = spec.fft_size; size > 1; size >>= 1)
            ++plan->log2;

        auto pipeline = [&](const char* source) {
            wgpu::ShaderSourceWGSL wgsl{};
            wgsl.code = source;
            wgpu::ShaderModuleDescriptor shader_descriptor{};
            shader_descriptor.nextInChain = &wgsl;
            auto module = impl_->device.CreateShaderModule(&shader_descriptor);
            wgpu::ComputePipelineDescriptor pipeline_descriptor{};
            pipeline_descriptor.compute.module = module;
            pipeline_descriptor.compute.entryPoint = "main";
            return impl_->device.CreateComputePipeline(&pipeline_descriptor);
        };

        auto make_buffer = [&](std::size_t bytes, wgpu::BufferUsage usage) {
            wgpu::BufferDescriptor descriptor{};
            descriptor.size = bytes;
            descriptor.usage = usage;
            return impl_->device.CreateBuffer(&descriptor);
        };
        auto bind_three = [&](const wgpu::ComputePipeline& pipeline_value,
                              const wgpu::Buffer& first, const wgpu::Buffer& second,
                              const wgpu::Buffer& third) {
            wgpu::BindGroupEntry entries[3]{};
            for (std::uint32_t index = 0; index < 3; ++index)
                entries[index].binding = index;
            entries[0].buffer = first;
            entries[0].size = first.GetSize();
            entries[1].buffer = second;
            entries[1].size = second.GetSize();
            entries[2].buffer = third;
            entries[2].size = third.GetSize();
            wgpu::BindGroupDescriptor descriptor{};
            descriptor.layout = pipeline_value.GetBindGroupLayout(0);
            descriptor.entryCount = 3;
            descriptor.entries = entries;
            return impl_->device.CreateBindGroup(&descriptor);
        };

        if (!impl_->push_error_scopes())
            return false;
        error_scopes_pushed = true;
        const auto fail_preparation = [&] {
            if (error_scopes_pushed) {
                (void)impl_->pop_error_scopes();
                error_scopes_pushed = false;
            }
            return false;
        };
        if (impl_->options.fault == Fault::ConvolutionPrepareAfterScopesFailure) {
            ++impl_->stats.fault_injections;
            return fail_preparation();
        }
        plan->fft = pipeline(kSharedIoFftWgsl);
        const auto spectral_gain_source =
            spec.spectral_per_hop_gains ? shared_spectral_gain_kernel(spec.fft_size, spec.channels)
                                        : std::string{};
        plan->multiply =
            pipeline(spec.spectral_per_hop_gains ? spectral_gain_source.c_str() : kSharedIoMulWgsl);
        const auto storage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        plan->ir =
            make_buffer(static_cast<std::size_t>(spec.fft_size) * 2u * sizeof(float), storage);
        if (!plan->fft || !plan->multiply || !plan->ir)
            return fail_preparation();

        impl_->queue.WriteBuffer(plan->ir, 0, spec.normalized_ir_spectrum.data(),
                                 static_cast<std::size_t>(spec.fft_size) * 2u * sizeof(float));
        struct Params {
            std::uint32_t n;
            std::uint32_t ns;
            float sign;
            std::uint32_t batch;
        };
        for (std::uint32_t stage = 0; stage < plan->log2; ++stage) {
            const auto uniform_usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
            auto forward = make_buffer(sizeof(Params), uniform_usage);
            auto inverse = make_buffer(sizeof(Params), uniform_usage);
            if (!forward || !inverse)
                return fail_preparation();
            const Params forward_params{plan->fft_size, 1u << stage, -1.0f, plan->channels};
            const Params inverse_params{plan->fft_size, 1u << stage, 1.0f, plan->channels};
            impl_->queue.WriteBuffer(forward, 0, &forward_params, sizeof(forward_params));
            impl_->queue.WriteBuffer(inverse, 0, &inverse_params, sizeof(inverse_params));
            plan->forward_uniforms.push_back(std::move(forward));
            plan->inverse_uniforms.push_back(std::move(inverse));
        }

        if (spec.spectral_hop) {
            const auto kernels =
                shared_spectral_kernels(spec.fft_size, spec.spectral_hop, spec.channels);
            plan->append = pipeline(kernels[0].c_str());
            plan->window = pipeline(kernels[1].c_str());
            plan->ola = pipeline(kernels[2].c_str());
            plan->output = pipeline(kernels[3].c_str());
            // Mutable history + OLA + norm, followed by the immutable window.
            const auto n = spec.fft_size;
            const auto window =
                signal::WindowFunction::generate(n, signal::WindowFunction::Type::hann);
            const auto window_offset = 3u * n * spec.channels + 2u * n;
            std::vector<float> initial(window_offset + n, 0.0f);
            std::copy(window.begin(), window.end(), initial.begin() + window_offset);
            plan->spectral_state = make_buffer(initial.size() * sizeof(float), storage);
            if (!plan->append || !plan->window || !plan->ola || !plan->output ||
                !plan->spectral_state)
                return fail_preparation();
            impl_->queue.WriteBuffer(plan->spectral_state, 0, initial.data(),
                                     initial.size() * sizeof(float));
        }

        plan->slots.resize(impl_->slots.size());
        for (const auto* slot : impl_->slots) {
            auto& groups = plan->slots[slot->index];
            groups.a = make_buffer(plan->bytes, storage);
            groups.b = make_buffer(plan->bytes, storage);
            groups.product = make_buffer(plan->bytes, storage);
            if (!groups.a || !groups.b || !groups.product)
                return fail_preparation();
            wgpu::Buffer source = slot->input_buffer;
            if (spec.spectral_hop) {
                groups.windowed = make_buffer(plan->bytes, storage);
                groups.synthesized = make_buffer(plan->bytes, storage);
                if (!groups.windowed || !groups.synthesized)
                    return fail_preparation();
                groups.append = bind_three(plan->append, slot->input_buffer, plan->spectral_state,
                                           groups.windowed);
                groups.window = bind_three(plan->window, slot->input_buffer, plan->spectral_state,
                                           groups.windowed);
                groups.ola = bind_three(plan->ola, slot->input_buffer, plan->spectral_state,
                                        groups.synthesized);
                groups.output = bind_three(plan->output, slot->input_buffer, plan->spectral_state,
                                           slot->output_buffer);
                if (!groups.append || !groups.window || !groups.ola || !groups.output)
                    return fail_preparation();
                source = groups.windowed;
            }
            wgpu::Buffer destination = groups.a;
            for (std::uint32_t stage = 0; stage < plan->log2; ++stage) {
                auto group =
                    bind_three(plan->fft, source, destination, plan->forward_uniforms[stage]);
                if (!group)
                    return fail_preparation();
                groups.forward.push_back(std::move(group));
                source = destination;
                destination = destination.Get() == groups.a.Get() ? groups.b : groups.a;
            }
            groups.multiply = bind_three(
                plan->multiply, source, spec.spectral_per_hop_gains ? slot->input_buffer : plan->ir,
                groups.product);
            if (!groups.multiply)
                return fail_preparation();

            source = groups.product;
            destination = groups.a;
            for (std::uint32_t stage = 0; stage < plan->log2; ++stage) {
                if (stage + 1u == plan->log2)
                    destination = spec.spectral_hop ? groups.synthesized : slot->output_buffer;
                auto group =
                    bind_three(plan->fft, source, destination, plan->inverse_uniforms[stage]);
                if (!group)
                    return fail_preparation();
                groups.inverse.push_back(std::move(group));
                source = destination;
                if (stage + 1u < plan->log2)
                    destination = destination.Get() == groups.a.Get() ? groups.b : groups.a;
            }
        }

        const bool scopes_clean = impl_->pop_error_scopes();
        error_scopes_pushed = false;
        if (!scopes_clean)
            return false;
        impl_->convolution = std::move(plan);
        return true;
    } catch (...) {
        if (error_scopes_pushed)
            (void)impl_->pop_error_scopes();
        return false;
    }
}

bool DawnSharedIoProvider::prepare_wavenet_program(
    const WavenetProgramSpec& spec, std::span<const SlotBufferHandle> handles) noexcept {
    if (!impl_ || !impl_->accepting || impl_->wavenet || handles.empty() ||
        !validate_wavenet_spec(spec).accepted() || spec.stream_instances != 1)
        return false;
    // The first layer of array 0 starts each block's head sum (head_init), so
    // the plan needs at least one layer there. The spec validator already
    // rejects empty arrays; this keeps the kernel's precondition local.
    if (spec.arrays.empty() || spec.arrays.front().dilations.empty())
        return false;
    try {
        auto plan = std::make_unique<Impl::WavenetPlan>();
        plan->block_size = spec.block_size;
        plan->weight_count = static_cast<std::uint32_t>(spec.weights.size());
        auto make_pipeline = [&](const char* source) {
            wgpu::ShaderSourceWGSL wgsl{};
            wgsl.code = source;
            wgpu::ShaderModuleDescriptor sd{};
            sd.nextInChain = &wgsl;
            auto module = impl_->device.CreateShaderModule(&sd);
            wgpu::ComputePipelineDescriptor pd{};
            pd.compute.module = module;
            pd.compute.entryPoint = "main";
            return impl_->device.CreateComputePipeline(&pd);
        };
        auto make_storage = [&](std::size_t size) {
            wgpu::BufferDescriptor d{};
            d.size = size;
            d.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopySrc |
                      wgpu::BufferUsage::CopyDst;
            return impl_->device.CreateBuffer(&d);
        };
        auto make_uniform = [&](const void* data, std::size_t size) {
            wgpu::BufferDescriptor d{};
            d.size = size;
            d.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
            auto buffer = impl_->device.CreateBuffer(&d);
            if (buffer)
                impl_->queue.WriteBuffer(buffer, 0, data, size);
            return buffer;
        };
        auto bind = [&](const wgpu::ComputePipeline& pipeline, const wgpu::BindGroupEntry* entries,
                        std::uint32_t count) {
            wgpu::BindGroupDescriptor d{};
            d.layout = pipeline.GetBindGroupLayout(0);
            d.entryCount = count;
            d.entries = entries;
            return impl_->device.CreateBindGroup(&d);
        };

        if (!impl_->push_error_scopes())
            return false;
        struct ErrorScopeGuard {
            Impl* impl;
            bool active = true;
            ~ErrorScopeGuard() {
                if (active)
                    (void)impl->pop_error_scopes();
            }
            bool close() noexcept {
                if (!active)
                    return true;
                active = false;
                return impl->pop_error_scopes();
            }
        } error_scope{impl_.get()};

        plan->rechannel = make_pipeline(kSharedIoWavenetRechannelWgsl);
        const bool nam_a1 = is_standard_nam_a1(spec);
        plan->layer = make_pipeline(nam_a1 ? kA1WavenetLayerWgsl : kSharedIoWavenetLayerWgsl);
        plan->head = make_pipeline(nam_a1 ? kA1WavenetHeadWgsl : kSharedIoWavenetHeadWgsl);
        plan->scale = make_pipeline(kSharedIoWavenetScaleWgsl);
        plan->advance = make_pipeline(kSharedIoWavenetAdvanceWgsl);
        plan->weights = make_storage(spec.weights.size() * sizeof(float));
        plan->position = make_storage(4u * sizeof(std::uint32_t));
        if (!plan->rechannel || !plan->layer || !plan->head || !plan->scale || !plan->advance ||
            !plan->weights || !plan->position)
            return false;
        impl_->queue.WriteBuffer(plan->weights, 0, spec.weights.data(),
                                 spec.weights.size() * sizeof(float));
        const std::uint32_t initial_position[4] = {
            0u, static_cast<std::uint32_t>(spec.weights.size()), spec.block_size, 0u};
        impl_->queue.WriteBuffer(plan->position, 0, initial_position, sizeof(initial_position));
        // A ring holds at least `pad + B` columns, rounded up to a power of two
        // so the shaders wrap with a mask and the u32 position never skews it.
        // The validator caps pad + B at kWavenetMaxRingColumns; the arithmetic
        // is 64-bit so a larger value can never wrap the doubling loop.
        const auto ring_columns = [&](std::uint32_t pad) {
            const std::uint64_t needed = std::uint64_t{pad} + spec.block_size;
            std::uint64_t columns = 1;
            while (columns < needed && columns <= kWavenetMaxRingColumns)
                columns <<= 1;
            return columns;
        };
        // Refuse, before allocating anything, a ring the validator's cap allows
        // but this device cannot bind as one storage buffer.
        {
            wgpu::Limits limits{};
            if (impl_->device.GetLimits(&limits) != wgpu::Status::Success)
                return false;
            for (const auto& layer : spec.arrays) {
                for (std::size_t activation = 0; activation <= layer.dilations.size();
                     ++activation) {
                    const auto pad =
                        activation < layer.dilations.size()
                            ? wavenet_causal_pad(layer.kernel, layer.dilations[activation])
                            : 0u;
                    const auto columns = ring_columns(pad);
                    if (columns > kWavenetMaxRingColumns ||
                        std::uint64_t{layer.channels} * columns * sizeof(float) >
                            limits.maxStorageBufferBindingSize)
                        return false;
                }
            }
        }

        struct RcU {
            std::uint32_t in_ch, out_ch, B, woff, src_mask, dst_mask, src_ring, p1;
        };
        struct LyU {
            std::uint32_t C, K, B, dil, Z, gated, in_mask, conv_w, conv_b, mix_w, l1_w, l1_b,
                out_mask, S, head_init, p3;
        };
        struct HdU {
            std::uint32_t C, H, B, hr_w, hr_b, bias, p0, p1;
        };
        struct ScU {
            std::uint32_t B, H;
            float scale;
            std::uint32_t p0;
        };

        std::uint64_t weight_offset = 0;
        plan->arrays.reserve(spec.arrays.size());
        for (std::size_t index = 0; index < spec.arrays.size(); ++index) {
            const auto& layer = spec.arrays[index];
            const auto C = layer.channels;
            const auto K = layer.kernel;
            const auto H = layer.head_size;
            const auto Z = layer.gated ? 2u * C : C;
            Impl::WavenetPlan::Array array;
            array.channels = C;
            array.head_size = H;
            array.layers = static_cast<std::uint32_t>(layer.dilations.size());
            array.pads.reserve(layer.dilations.size() + 1u);
            for (const auto dilation : layer.dilations)
                array.pads.push_back(wavenet_causal_pad(K, dilation));
            array.pads.push_back(0);
            array.samples_per_group = Z <= 64u ? 64u / Z : 1u;
            array.rings.reserve(layer.dilations.size() + 1u);
            array.ring_masks.reserve(layer.dilations.size() + 1u);
            for (std::size_t activation = 0; activation <= layer.dilations.size(); ++activation) {
                const auto columns =
                    static_cast<std::uint32_t>(ring_columns(array.pads[activation]));
                const auto ring_floats = static_cast<std::size_t>(C) * columns;
                auto ring = make_storage(ring_floats * sizeof(float));
                if (!ring)
                    return false;
                std::vector<float> zero_ring(ring_floats, 0.0f);
                impl_->queue.WriteBuffer(ring, 0, zero_ring.data(), ring_floats * sizeof(float));
                array.rings.push_back(std::move(ring));
                array.ring_masks.push_back(columns - 1u);
            }

            const auto rc_w = static_cast<std::uint32_t>(weight_offset);
            weight_offset += static_cast<std::uint64_t>(C) * layer.input_size;
            const auto source_mask = index == 0 ? 0u : plan->arrays[index - 1].ring_masks.back();
            const RcU rcu{layer.input_size,     C,
                          spec.block_size,      rc_w,
                          source_mask,          array.ring_masks.front(),
                          index == 0 ? 0u : 1u, 0};
            array.rechannel_u = make_uniform(&rcu, sizeof(rcu));
            if (!array.rechannel_u)
                return false;

            array.layer_u.reserve(layer.dilations.size());
            for (std::size_t layer_index = 0; layer_index < layer.dilations.size(); ++layer_index) {
                const auto dilation = layer.dilations[layer_index];
                const auto conv_w = static_cast<std::uint32_t>(weight_offset);
                weight_offset += static_cast<std::uint64_t>(Z) * C * K;
                const auto conv_b = static_cast<std::uint32_t>(weight_offset);
                weight_offset += Z;
                const auto mix_w = static_cast<std::uint32_t>(weight_offset);
                weight_offset += static_cast<std::uint64_t>(Z) * layer.condition_size;
                const auto l1_w = static_cast<std::uint32_t>(weight_offset);
                weight_offset += static_cast<std::uint64_t>(C) * C;
                const auto l1_b = static_cast<std::uint32_t>(weight_offset);
                weight_offset += C;
                const LyU lyu{C,
                              K,
                              spec.block_size,
                              dilation,
                              Z,
                              layer.gated,
                              array.ring_masks[layer_index],
                              conv_w,
                              conv_b,
                              mix_w,
                              l1_w,
                              l1_b,
                              array.ring_masks[layer_index + 1u],
                              array.samples_per_group,
                              (index == 0 && layer_index == 0) ? 1u : 0u,
                              0};
                auto uniform = make_uniform(&lyu, sizeof(lyu));
                if (!uniform)
                    return false;
                array.layer_u.push_back(std::move(uniform));
            }

            const auto head_w = static_cast<std::uint32_t>(weight_offset);
            weight_offset += static_cast<std::uint64_t>(H) * C;
            const auto head_b = static_cast<std::uint32_t>(weight_offset);
            if (layer.head_bias)
                weight_offset += H;
            const HdU hdu{C, H, spec.block_size, head_w, head_b, layer.head_bias, 0, 0};
            array.head_u = make_uniform(&hdu, sizeof(hdu));
            if (!array.head_u)
                return false;
            plan->arrays.push_back(std::move(array));
        }
        if (weight_offset + 1u != spec.weights.size())
            return false;

        const auto& final_array = plan->arrays.back();
        const ScU scu{spec.block_size, final_array.head_size, spec.head_scale, 0};
        plan->scale_u = make_uniform(&scu, sizeof(scu));
        if (!plan->scale_u)
            return false;

        wgpu::BindGroupEntry advance_entry{
            .binding = 0, .buffer = plan->position, .size = plan->position.GetSize()};
        plan->advance_group = bind(plan->advance, &advance_entry, 1);
        if (!plan->advance_group)
            return false;

        plan->slots.resize(impl_->slots.size());
        for (const auto& handle : handles) {
            if (handle.slot >= plan->slots.size() || !validate_slot_buffers(handle))
                return false;
            const auto* input = static_cast<const wgpu::Buffer*>(handle.input_buffer);
            const auto* output = static_cast<const wgpu::Buffer*>(handle.output_buffer);
            if (input == nullptr || output == nullptr)
                return false;
            auto& slot_groups = plan->slots[handle.slot];
            slot_groups.arrays.resize(plan->arrays.size());

            // Head sums are block-local, so each slot keeps its own; a head
            // rechannel writes straight into the next array's head sum (its
            // seed: head_size == next channels) and the last array writes headout.
            for (std::size_t index = 0; index < plan->arrays.size(); ++index) {
                const auto& array = plan->arrays[index];
                auto& groups = slot_groups.arrays[index];
                groups.headacc = make_storage(static_cast<std::size_t>(array.channels) *
                                              spec.block_size * sizeof(float));
                if (!groups.headacc)
                    return false;
                if (index + 1u == plan->arrays.size()) {
                    groups.headout = make_storage(static_cast<std::size_t>(array.head_size) *
                                                  spec.block_size * sizeof(float));
                    if (!groups.headout)
                        return false;
                }
            }

            for (std::size_t index = 0; index < plan->arrays.size(); ++index) {
                const auto& array = plan->arrays[index];
                auto& groups = slot_groups.arrays[index];
                const auto& rechannel_source =
                    index == 0 ? *input : plan->arrays[index - 1].rings.back();
                wgpu::BindGroupEntry rechannel_entries[5]{};
                rechannel_entries[0] = {
                    .binding = 0, .buffer = plan->weights, .size = plan->weights.GetSize()};
                rechannel_entries[1] = {
                    .binding = 1, .buffer = rechannel_source, .size = rechannel_source.GetSize()};
                rechannel_entries[2] = {.binding = 2,
                                        .buffer = array.rings.front(),
                                        .size = array.rings.front().GetSize()};
                rechannel_entries[3] = {
                    .binding = 3, .buffer = array.rechannel_u, .size = array.rechannel_u.GetSize()};
                rechannel_entries[4] = {
                    .binding = 4, .buffer = plan->position, .size = plan->position.GetSize()};
                groups.rechannel = bind(plan->rechannel, rechannel_entries, 5);

                groups.layers.reserve(array.layers);
                for (std::uint32_t layer_index = 0; layer_index < array.layers; ++layer_index) {
                    wgpu::BindGroupEntry layer_entries[7]{};
                    layer_entries[0] = {
                        .binding = 0, .buffer = plan->weights, .size = plan->weights.GetSize()};
                    layer_entries[1] = {.binding = 1,
                                        .buffer = array.rings[layer_index],
                                        .size = array.rings[layer_index].GetSize()};
                    layer_entries[2] = {.binding = 2,
                                        .buffer = array.rings[layer_index + 1u],
                                        .size = array.rings[layer_index + 1u].GetSize()};
                    layer_entries[3] = {.binding = 3, .buffer = *input, .size = input->GetSize()};
                    layer_entries[4] = {
                        .binding = 4, .buffer = groups.headacc, .size = groups.headacc.GetSize()};
                    layer_entries[5] = {.binding = 5,
                                        .buffer = array.layer_u[layer_index],
                                        .size = array.layer_u[layer_index].GetSize()};
                    layer_entries[6] = {
                        .binding = 6, .buffer = plan->position, .size = plan->position.GetSize()};
                    auto group = bind(plan->layer, layer_entries, 7);
                    if (!group)
                        return false;
                    groups.layers.push_back(std::move(group));
                }

                const auto& head_target = index + 1u < plan->arrays.size()
                                              ? slot_groups.arrays[index + 1u].headacc
                                              : groups.headout;
                wgpu::BindGroupEntry head_entries[4]{};
                head_entries[0] = {
                    .binding = 0, .buffer = plan->weights, .size = plan->weights.GetSize()};
                head_entries[1] = {
                    .binding = 1, .buffer = groups.headacc, .size = groups.headacc.GetSize()};
                head_entries[2] = {
                    .binding = 2, .buffer = head_target, .size = head_target.GetSize()};
                head_entries[3] = {
                    .binding = 3, .buffer = array.head_u, .size = array.head_u.GetSize()};
                groups.head = bind(plan->head, head_entries, 4);
                if (!groups.rechannel || !groups.head)
                    return false;
            }

            const auto& final_groups = slot_groups.arrays.back();
            wgpu::BindGroupEntry scale_entries[3]{};
            scale_entries[0] = {.binding = 0,
                                .buffer = final_groups.headout,
                                .size = final_groups.headout.GetSize()};
            scale_entries[1] = {.binding = 1, .buffer = *output, .size = output->GetSize()};
            scale_entries[2] = {
                .binding = 2, .buffer = plan->scale_u, .size = plan->scale_u.GetSize()};
            slot_groups.scale = bind(plan->scale, scale_entries, 3);
            if (!slot_groups.scale)
                return false;
        }

        if (!error_scope.close())
            return false;
        impl_->wavenet = std::move(plan);
        return true;
    } catch (...) {
        return false;
    }
}

bool DawnSharedIoProvider::prepare_a2_program(const A2ProgramSpec& spec,
                                              std::span<const SlotBufferHandle> handles) noexcept {
    if (!impl_ || !impl_->accepting || impl_->a2 || handles.empty() || device_lost() ||
        impl_->uncaptured_error_generation.load(std::memory_order_acquire) != 0 ||
        !validate_a2_spec(spec).accepted())
        return false;
    try {
        const auto shader_plan = make_a2_shader_plan(spec);
        if (!shader_plan || shader_plan->params.empty() || shader_plan->state_samples == 0)
            return false;
        const auto block_bytes = static_cast<std::uint64_t>(spec.block_size) * sizeof(float);
        if (block_bytes > std::numeric_limits<std::size_t>::max())
            return false;
        for (const auto& handle : handles) {
            if (!validate_slot_buffers(handle))
                return false;
            const auto slot =
                std::find_if(impl_->slots.begin(), impl_->slots.end(), [&](const auto* candidate) {
                    return candidate != nullptr && candidate->index == handle.slot &&
                           !candidate->retired && handle.input_buffer == &candidate->input_buffer &&
                           handle.output_buffer == &candidate->output_buffer &&
                           handle.generation == candidate->handle_generation;
                });
            if (slot == impl_->slots.end())
                return false;
            // The kernel writes one mono block. Allocation padding is private,
            // but the arena exposes the entire logical extent to its consumer.
            if ((*slot)->input_logical_bytes != block_bytes ||
                (*slot)->output_logical_bytes != block_bytes)
                return false;
            for (const auto& prior : handles) {
                if (&prior == &handle)
                    break;
                if (prior.slot == handle.slot || (prior.input_buffer == handle.input_buffer &&
                                                  prior.output_buffer == handle.output_buffer &&
                                                  prior.generation == handle.generation))
                    return false;
            }
        }
        const auto history_bytes =
            static_cast<std::uint64_t>(shader_plan->state_samples) * sizeof(float);
        const auto params_bytes =
            static_cast<std::uint64_t>(shader_plan->params.size()) * sizeof(std::uint32_t);
        const auto weights_bytes = static_cast<std::uint64_t>(spec.weights.size()) * sizeof(float);
        if (history_bytes > std::numeric_limits<std::size_t>::max() ||
            params_bytes > std::numeric_limits<std::size_t>::max() ||
            weights_bytes > std::numeric_limits<std::size_t>::max())
            return false;
        wgpu::Limits limits{};
        if (impl_->device.GetLimits(&limits) != wgpu::Status::Success)
            return false;
        const auto fits_device_buffer = [&](std::uint64_t bytes) {
            return bytes <= limits.maxBufferSize && bytes <= limits.maxStorageBufferBindingSize;
        };
        if (!fits_device_buffer(history_bytes) || !fits_device_buffer(params_bytes) ||
            !fits_device_buffer(weights_bytes) || block_bytes > limits.maxBufferSize ||
            block_bytes > limits.maxStorageBufferBindingSize)
            return false;

        auto plan = std::make_unique<Impl::A2Plan>();
        plan->block_size = spec.block_size;
        plan->channels = a2_channels(spec.kind);
        plan->weight_count = static_cast<std::uint32_t>(spec.weights.size());
        plan->params_data = shader_plan->params;
        if (impl_->next_a2_generation == std::numeric_limits<std::uint64_t>::max())
            return false;
        plan->generation = impl_->next_a2_generation++;

        auto make_pipeline = [&](const char* source) {
            wgpu::ShaderSourceWGSL wgsl{};
            wgsl.code = source;
            wgpu::ShaderModuleDescriptor descriptor{};
            descriptor.nextInChain = &wgsl;
            const auto module = impl_->device.CreateShaderModule(&descriptor);
            wgpu::ComputePipelineDescriptor pipeline_descriptor{};
            pipeline_descriptor.compute.module = module;
            pipeline_descriptor.compute.entryPoint = "main";
            return impl_->device.CreateComputePipeline(&pipeline_descriptor);
        };
        auto make_storage = [](const wgpu::Device& device, std::size_t bytes,
                               bool copy_source = false) {
            wgpu::BufferDescriptor descriptor{};
            descriptor.size = bytes;
            descriptor.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
            if (copy_source)
                descriptor.usage |= wgpu::BufferUsage::CopySrc;
            return device.CreateBuffer(&descriptor);
        };
        auto bind = [&](const wgpu::Buffer& input, const wgpu::Buffer& output) {
            wgpu::BindGroupEntry entries[5]{};
            entries[0] = {.binding = 0, .buffer = input, .size = input.GetSize()};
            entries[1] = {.binding = 1, .buffer = output, .size = output.GetSize()};
            entries[2] = {.binding = 2, .buffer = plan->weights, .size = plan->weights.GetSize()};
            entries[3] = {.binding = 3, .buffer = plan->params, .size = plan->params.GetSize()};
            entries[4] = {.binding = 4, .buffer = plan->history, .size = plan->history.GetSize()};
            wgpu::BindGroupDescriptor descriptor{};
            descriptor.layout = plan->pipeline.GetBindGroupLayout(0);
            descriptor.entryCount = 5;
            descriptor.entries = entries;
            return impl_->device.CreateBindGroup(&descriptor);
        };

        if (!impl_->push_error_scopes())
            return false;
        struct ErrorScopeGuard {
            Impl* impl;
            bool active = true;
            ~ErrorScopeGuard() {
                if (active)
                    (void)impl->pop_error_scopes();
            }
            bool close() noexcept {
                if (!active)
                    return true;
                active = false;
                return impl->pop_error_scopes();
            }
        } error_scope{impl_.get()};

        plan->pipeline = make_pipeline(a2_shader_source(spec).c_str());
        plan->weights = make_storage(impl_->device, static_cast<std::size_t>(weights_bytes));
        plan->params = make_storage(impl_->device, static_cast<std::size_t>(params_bytes),
                                    impl_->options.enable_a2_position_probe_for_testing);
        plan->history = make_storage(impl_->device, static_cast<std::size_t>(history_bytes));
        if (!plan->pipeline || !plan->weights || !plan->params || !plan->history)
            return false;

        // Clear the persistent history in queue order before any future block
        // can be submitted. No host readback or audio-thread operation is
        // involved in this initialization.
        auto clear_encoder = impl_->device.CreateCommandEncoder();
        if (!clear_encoder)
            return false;
        clear_encoder.ClearBuffer(plan->history, 0, plan->history.GetSize());
        auto clear_commands = clear_encoder.Finish();
        if (!clear_commands)
            return false;

        plan->slots.reserve(handles.size());
        for (const auto& handle : handles) {
            const auto slot =
                std::find_if(impl_->slots.begin(), impl_->slots.end(), [&](const auto* candidate) {
                    return candidate != nullptr && candidate->index == handle.slot &&
                           !candidate->retired && handle.input_buffer == &candidate->input_buffer &&
                           handle.output_buffer == &candidate->output_buffer &&
                           handle.generation == candidate->handle_generation;
                });
            if (slot == impl_->slots.end())
                return false;
            auto bind_group = bind((*slot)->input_buffer, (*slot)->output_buffer);
            if (!bind_group)
                return false;
            plan->slots.push_back({.index = handle.slot,
                                   .generation = handle.generation,
                                   .physical_slot = *slot,
                                   .bind_group = std::move(bind_group)});
        }
        impl_->queue.WriteBuffer(plan->weights, 0, spec.weights.data(),
                                 static_cast<std::size_t>(weights_bytes));
        impl_->queue.WriteBuffer(plan->params, 0, plan->params_data.data(),
                                 static_cast<std::size_t>(params_bytes));
        impl_->submit_a2_history(clear_commands);
        if (impl_->options.fault == Fault::ObserveDeviceLossDuringA2Prepare) {
            ++impl_->stats.fault_injections;
            impl_->device_lost.store(true, std::memory_order_release);
        } else if (impl_->options.fault == Fault::ObserveUncapturedErrorDuringA2Prepare) {
            ++impl_->stats.fault_injections;
            impl_->uncaptured_error_generation.fetch_add(1, std::memory_order_release);
        }
        // Scope collection pumps unrelated device callbacks. A clean scope
        // cannot authorize a plan after a device health transition.
        if (!error_scope.close() || device_lost() ||
            impl_->uncaptured_error_generation.load(std::memory_order_acquire) != 0)
            return false;
        impl_->a2 = std::move(plan);
        return true;
    } catch (...) {
        return false;
    }
}

bool DawnSharedIoProvider::submit_convolution_program(
    const SlotResources& resources, SlotToken token,
    std::shared_ptr<SharedIoTerminalInbox> inbox) noexcept {
    if (!impl_ || !impl_->convolution)
        return false;
    auto& plan = *impl_->convolution;
    if (plan.spectral_hop && plan.has_sequence &&
        (plan.last_sequence == std::numeric_limits<std::uint64_t>::max() ||
         token.stream_sequence != plan.last_sequence + 1u))
        return false;
    if (!submit_impl(resources, token, std::move(inbox), 1))
        return false;
    plan.last_sequence = token.stream_sequence;
    plan.has_sequence = true;
    return true;
}

bool DawnSharedIoProvider::submit_wavenet_program(
    const SlotResources& resources, SlotToken token,
    std::shared_ptr<SharedIoTerminalInbox> inbox) noexcept {
    if (!impl_ || !impl_->wavenet)
        return false;
    auto& plan = *impl_->wavenet;
    if (plan.has_submitted_sequence &&
        (plan.last_submitted_sequence == std::numeric_limits<std::uint64_t>::max() ||
         token.stream_sequence != plan.last_submitted_sequence + 1u))
        return false;
    if (!submit_impl(resources, token, std::move(inbox), 2))
        return false;
    plan.last_submitted_sequence = token.stream_sequence;
    plan.has_submitted_sequence = true;
    return true;
}

bool DawnSharedIoProvider::submit_a2_program(
    const SlotResources& resources, SlotToken token,
    std::shared_ptr<SharedIoTerminalInbox> inbox) noexcept {
    return submit_a2_program(resources, token, std::move(inbox), 0);
}

bool DawnSharedIoProvider::submit_a2_program(const SlotResources& resources, SlotToken token,
                                             std::shared_ptr<SharedIoTerminalInbox> inbox,
                                             std::uint64_t preparation_generation) noexcept {
    if (a2_failed() || impl_->a2->position_map ||
        (preparation_generation != 0 && impl_->a2->generation != preparation_generation))
        return false;
    auto& plan = *impl_->a2;
    if (plan.has_submitted_sequence &&
        (plan.last_submitted_sequence == std::numeric_limits<std::uint64_t>::max() ||
         token.stream_sequence != plan.last_submitted_sequence + 1u))
        return false;
    if (!submit_impl(resources, token, std::move(inbox), 3))
        return false;
    if (!plan.next_retirement)
        plan.next_retirement = token.stream_sequence;
    plan.last_submitted_sequence = token.stream_sequence;
    plan.has_submitted_sequence = true;
    return true;
}

bool DawnSharedIoProvider::submit(const SlotResources& resources, SlotToken token,
                                  std::shared_ptr<SharedIoTerminalInbox> terminal_inbox) noexcept {
    return submit_impl(resources, token, std::move(terminal_inbox), 0);
}

bool DawnSharedIoProvider::release_wavenet_program() noexcept {
    if (!impl_ || !impl_->wavenet)
        return true;
    if (impl_->reset_pending())
        return false;
    for (const auto* slot : impl_->slots)
        if (slot->submission.accepted)
            return false;
    impl_->wavenet.reset();
    return true;
}

bool DawnSharedIoProvider::release_a2_program() noexcept {
    return release_a2_program(0);
}

bool DawnSharedIoProvider::release_a2_program(std::uint64_t preparation_generation) noexcept {
    if (!impl_ || !impl_->a2)
        return true;
    if (preparation_generation != 0 && impl_->a2->generation != preparation_generation)
        return false;
    if (impl_->a2->position_map ||
        impl_->error_scopes->remaining.load(std::memory_order_acquire) != 0 ||
        impl_->a2_history.load(std::memory_order_acquire) != Impl::HistoryFence::Idle)
        return false;
    for (const auto* slot : impl_->slots)
        if (slot->submission.accepted)
            return false;
    impl_->a2.reset();
    return true;
}

bool DawnSharedIoProvider::restart_wavenet_sequence() noexcept {
    if (!can_resume_after_drain() || !impl_->wavenet)
        return false;
    auto& plan = *impl_->wavenet;
    plan.has_submitted_sequence = false;
    plan.last_submitted_sequence = 0;
    return true;
}

bool DawnSharedIoProvider::reset_wavenet_history(std::uint32_t next_position) noexcept {
    if (!can_resume_after_drain() || !impl_->wavenet)
        return false;
    auto& plan = *impl_->wavenet;
    const auto deadline = impl_->drain_deadline();
    if (!impl_->push_error_scopes())
        return false;
    auto encoder = impl_->device.CreateCommandEncoder();
    if (encoder) {
        for (const auto& array : plan.arrays)
            for (const auto& ring : array.rings)
                encoder.ClearBuffer(ring, 0, ring.GetSize());
    }
    auto commands = encoder ? encoder.Finish() : wgpu::CommandBuffer{};
    if (commands) {
        const std::uint32_t position[4] = {next_position, plan.weight_count, plan.block_size, 0u};
        impl_->reset_status.store(Impl::ResetStatus::Pending, std::memory_order_release);
        impl_->queue.WriteBuffer(plan.position, 0, position, sizeof(position));
        impl_->queue.Submit(1, &commands);
        impl_->queue.OnSubmittedWorkDone(
            Impl::callback_mode(),
            [](wgpu::QueueWorkDoneStatus status, wgpu::StringView, Impl* state) {
                const bool success = status == wgpu::QueueWorkDoneStatus::Success;
                state->reset_status.store(success ? Impl::ResetStatus::Complete
                                                  : Impl::ResetStatus::Failed,
                                          std::memory_order_release);
            },
            impl_.get());
    }
    // A clean scope confirms validation, not queue retirement. Even an invalid
    // reset must retain the rings and position buffer until the callback runs.
    const bool valid = impl_->pop_error_scopes(deadline);
    const bool retired = impl_->pump_until([&] { return !impl_->reset_pending(); }, deadline);
    if (!commands || !valid || !retired ||
        impl_->reset_status.load(std::memory_order_acquire) != Impl::ResetStatus::Complete ||
        impl_->uncaptured_error_generation.load(std::memory_order_acquire) != 0 ||
        !restart_wavenet_sequence()) {
        impl_->reusable = false;
        impl_->accepting = false;
        return false;
    }
    ++impl_->stats.wavenet_resets_completed;
    return true;
}

bool DawnSharedIoProvider::a2_failed() const noexcept {
    // Acquire errors published by the device callback before reporting health.
    if (!impl_ || !impl_->reusable || !impl_->a2 || impl_->a2->poisoned ||
        impl_->a2_history_blocked() || device_lost() ||
        impl_->uncaptured_error_generation.load(std::memory_order_acquire) != 0)
        return true;
    // An individual callback can report a failure before refresh() consumes
    // the aggregate result. Close admission immediately, without discarding
    // callbacks or disqualifying an earlier block that still owns its credit.
    for (const auto* slot : impl_->slots) {
        if (!slot || !slot->submission.accepted || !slot->submission.a2_block)
            continue;
        const auto& submission = slot->submission;
        if (submission.queue.load(std::memory_order_acquire) > 1 ||
            submission.readback.load(std::memory_order_acquire) > 1 ||
            submission.scope_error.load(std::memory_order_acquire))
            return true;
    }
    return false;
}

void DawnSharedIoProvider::pump_a2_callbacks_for_testing() noexcept {
    if (impl_ && impl_->a2)
        impl_->process_events();
}

DawnSharedIoProvider::A2CallbackEvidence
DawnSharedIoProvider::a2_callbacks_for_testing(std::uint64_t sequence) const noexcept {
    if (!impl_ || !impl_->a2)
        return {};
    for (const auto* slot : impl_->slots) {
        if (!slot)
            continue;
        const auto& submission = slot->submission;
        if (submission.accepted && submission.a2_block &&
            submission.token.stream_sequence == sequence) {
            const auto queue = submission.queue.load(std::memory_order_acquire);
            const auto readback = submission.readback.load(std::memory_order_acquire);
            return {
                .queue_success = queue == 1,
                .queue_failed = queue > 1,
                .scopes_clean = submission.scope.load(std::memory_order_acquire) == 1,
                .validation_error = submission.validation_error.load(std::memory_order_acquire),
                .readback_success = readback == 1,
                .readback_failed = readback > 1,
                .terminal_pending = submission.pending_terminal.has_value(),
                .queue_and_scopes_consumed = submission.queue_consumed && submission.scope_consumed,
                .scopes_pending = submission.scopes_pending.load(std::memory_order_acquire) != 0};
        }
    }
    return {};
}

std::optional<std::uint32_t>
DawnSharedIoProvider::read_a2_position_for_testing(std::uint64_t timeout_ns) noexcept {
    if (!impl_ || !impl_->options.enable_a2_position_probe_for_testing || !impl_->a2 ||
        !can_resume_after_drain())
        return std::nullopt;
    try {
        constexpr auto bytes = sizeof(std::uint32_t);
        wgpu::BufferDescriptor descriptor{};
        descriptor.size = bytes;
        descriptor.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst;
        auto readback = impl_->device.CreateBuffer(&descriptor);
        auto encoder = impl_->device.CreateCommandEncoder();
        if (!readback || !encoder)
            return std::nullopt;
        encoder.CopyBufferToBuffer(impl_->a2->params, 2 * bytes, readback, 0, bytes);
        auto commands = encoder.Finish();
        if (!commands)
            return std::nullopt;
        if (impl_->options.fault == Fault::RefuseA2PositionStorage) {
            ++impl_->stats.fault_injections;
            return std::nullopt;
        }
        auto& map = impl_->a2->position_map.emplace();
        map.readback = std::move(readback);
        const auto deadline =
            std::chrono::steady_clock::now() +
            std::chrono::nanoseconds(std::min<std::uint64_t>(timeout_ns, 2'000'000'000));
        impl_->queue.Submit(1, &commands);
        ++impl_->stats.a2_position_submissions;
        // No capturing callback or allocation after Submit. A timeout keeps
        // the map alive and blocks both program release and fresh submissions.
        map.readback.MapAsync(
            wgpu::MapMode::Read, 0, bytes, Impl::callback_mode(),
            [](wgpu::MapAsyncStatus result, wgpu::StringView, std::atomic<int>* status) {
                status->store(result == wgpu::MapAsyncStatus::Success ? 1 : 2,
                              std::memory_order_release);
            },
            &map.status);
        if (!impl_->pump_until([&] { return map.status.load(std::memory_order_acquire) != 0; },
                               deadline))
            return std::nullopt;
        std::optional<std::uint32_t> result;
        if (map.status.load(std::memory_order_acquire) == 1) {
            if (!device_lost()) {
                if (const auto* mapped = map.readback.GetConstMappedRange(0, bytes)) {
                    std::uint32_t position = 0;
                    std::memcpy(&position, mapped, bytes);
                    result = position;
                }
            }
            map.readback.Unmap();
        }
        impl_->a2->position_map.reset();
        return result;
    } catch (...) {
        return std::nullopt;
    }
}

bool DawnSharedIoProvider::reset_a2_history(std::uint32_t next_position) noexcept {
    return reset_a2_history(next_position, 0);
}

bool DawnSharedIoProvider::reset_a2_history(std::uint32_t next_position,
                                            std::uint64_t preparation_generation) noexcept {
    if (a2_failed() || !can_resume_after_drain())
        return false;
    auto& plan = *impl_->a2;
    if (preparation_generation != 0 && plan.generation != preparation_generation)
        return false;
    const auto deadline = impl_->drain_deadline();
    if (!impl_->push_error_scopes()) {
        plan.poisoned = true;
        return false;
    }
    const auto encoding_failed = [&] {
        (void)impl_->pop_error_scopes(deadline);
        plan.poisoned = true;
        return false;
    };
    auto encoder = impl_->device.CreateCommandEncoder();
    if (impl_->options.fault == Fault::FailA2ResetEncoder) {
        ++impl_->stats.fault_injections;
        encoder = nullptr;
    }
    if (!encoder)
        return encoding_failed();
    encoder.ClearBuffer(plan.history, 0, plan.history.GetSize());
    // An unaligned clear gives the failed finish a real validation error.
    // Its callback must still be counted if cleanup runs out of time.
    if (impl_->options.fault == Fault::FailA2ResetFinish)
        encoder.ClearBuffer(plan.history, 1, sizeof(float));
    auto commands = encoder.Finish();
    if (impl_->options.fault == Fault::FailA2ResetFinish) {
        ++impl_->stats.fault_injections;
        commands = nullptr;
    }
    if (!commands)
        return encoding_failed();
    // The parameter buffer is read/write in the A2 shader. Queue ordering
    // makes this seed visible before the clear command's next submission.
    plan.params_data[2] = next_position;
    impl_->queue.WriteBuffer(plan.params, 0, plan.params_data.data(),
                             plan.params_data.size() * sizeof(std::uint32_t));
    if (impl_->options.fault == Fault::DestroyA2HistoryBeforeResetSubmit) {
        // Finish succeeded with a valid buffer. Only queue submission can now
        // reject the command that references its destroyed backing.
        ++impl_->stats.fault_injections;
        plan.history.Destroy();
    }
    // Submit before popping the scopes. Dawn validates queue submission
    // asynchronously, so popping first would miss a reset command error and
    // falsely leave the causal state resumable.
    impl_->submit_a2_history(commands);
    impl_->fence_a2_history();
    // Model what an independent callback publishes while collecting the
    // reset scopes. These faults leave the submitted commands valid.
    if (impl_->options.fault == Fault::ObserveDeviceLossDuringA2Reset) {
        ++impl_->stats.fault_injections;
        impl_->device_lost.store(true, std::memory_order_release);
    } else if (impl_->options.fault == Fault::ObserveUncapturedErrorDuringA2Reset) {
        ++impl_->stats.fault_injections;
        impl_->uncaptured_error_generation.fetch_add(1, std::memory_order_release);
    }
    // Reset is serialized off the audio thread. A clean validation scope
    // alone does not prove that the clear reached the queue. Collect both
    // under one deadline. A timeout pins the callback until a later drain.
    wgpu::Future delayed_scope{};
    const bool delay_last = impl_->options.fault == Fault::DelayLastA2ResetScope;
    const bool scopes_clean =
        impl_->pop_error_scopes(deadline, delay_last ? &delayed_scope : nullptr);
    const bool settled = impl_->pump_until([&] { return impl_->a2_history_settled(); }, deadline);
    if (delay_last) {
        ++impl_->stats.fault_injections;
        impl_->delayed_reset_scope = delayed_scope;
    }
    if (!scopes_clean || !settled ||
        impl_->a2_history.load(std::memory_order_acquire) != Impl::HistoryFence::Idle ||
        a2_failed() || std::chrono::steady_clock::now() >= deadline) {
        plan.poisoned = true;
        return false;
    }
    plan.has_submitted_sequence = false;
    plan.last_submitted_sequence = 0;
    plan.next_retirement.reset();
    plan.failed_predecessor = false;
    return true;
}

bool DawnSharedIoProvider::read_wavenet_stream_position(std::uint32_t& position) noexcept {
    if (!can_resume_after_drain() || !impl_->wavenet)
        return false;
    wgpu::BufferDescriptor descriptor{};
    descriptor.size = sizeof(std::uint32_t);
    descriptor.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst;
    auto readback = impl_->device.CreateBuffer(&descriptor);
    auto encoder = impl_->device.CreateCommandEncoder();
    if (!readback || !encoder)
        return false;
    encoder.CopyBufferToBuffer(impl_->wavenet->position, 0, readback, 0, sizeof(std::uint32_t));
    auto commands = encoder.Finish();
    if (!commands)
        return false;
    impl_->queue.Submit(1, &commands);
    auto state = std::make_shared<std::atomic<int>>(0);
    readback.MapAsync(wgpu::MapMode::Read, 0, sizeof(std::uint32_t), Impl::callback_mode(),
                      [state](wgpu::MapAsyncStatus status, wgpu::StringView) {
                          state->store(status == wgpu::MapAsyncStatus::Success ? 1 : 2,
                                       std::memory_order_release);
                      });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (state->load(std::memory_order_acquire) == 0 &&
           std::chrono::steady_clock::now() < deadline) {
        impl_->instance.ProcessEvents();
        std::this_thread::yield();
    }
    if (state->load(std::memory_order_acquire) != 1)
        return false;
    std::memcpy(&position, readback.GetConstMappedRange(0, sizeof(std::uint32_t)),
                sizeof(std::uint32_t));
    readback.Unmap();
    return true;
}

bool DawnSharedIoProvider::release_convolution_program() noexcept {
    if (!impl_)
        return true;
    for (const auto* slot : impl_->slots) {
        if (slot->submission.accepted)
            return false;
    }
    impl_->convolution.reset();
    return true;
}

bool DawnSharedIoProvider::submit_impl(const SlotResources& resources, SlotToken token,
                                       std::shared_ptr<SharedIoTerminalInbox> terminal_inbox,
                                       unsigned kind) noexcept {
    auto* slot = impl_ ? impl_->resolve_slot(resources, true) : nullptr;
    if (!impl_ || !impl_->accepting || !impl_->reusable || !terminal_inbox || !slot ||
        slot->retired || token.slot != slot->index || slot->submission.accepted ||
        (impl_->options.fault == Fault::RejectBeforeSubmit &&
         impl_->options.fault_slot == slot->index)) {
        return false;
    }

    const bool use_convolution = kind == 1;
    const bool use_wavenet = kind == 2;
    const bool use_a2 = kind == 3;
    const Impl::ConvolutionPlan* convolution = nullptr;
    const Impl::WavenetPlan* wavenet = nullptr;
    const Impl::A2Plan* a2 = nullptr;
    if (use_convolution) {
        convolution = impl_->convolution.get();
        if (convolution == nullptr || slot->index >= convolution->slots.size())
            return false;
        const auto& groups = convolution->slots[slot->index];
        if (groups.forward.size() != convolution->log2 ||
            groups.inverse.size() != convolution->log2 || !groups.multiply) {
            return false;
        }
    } else if (use_wavenet) {
        wavenet = impl_->wavenet.get();
        if (wavenet == nullptr || slot->index >= wavenet->slots.size() ||
            wavenet->slots[slot->index].arrays.size() != wavenet->arrays.size() ||
            wavenet->slots[slot->index].arrays.empty())
            return false;
    } else if (use_a2) {
        a2 = impl_->a2.get();
        if (a2 == nullptr ||
            std::find_if(a2->slots.begin(), a2->slots.end(), [&](const auto& binding) {
                return binding.physical_slot == slot && binding.index == slot->index &&
                       binding.generation == slot->handle_generation && binding.bind_group;
            }) == a2->slots.end())
            return false;
    } else if (!impl_->pipeline || !slot->bind_group) {
        return false;
    }

    if (!impl_->push_error_scopes())
        return false;
    if (use_convolution && impl_->options.fault == Fault::ConvolutionSubmitAfterScopesFailure) {
        ++impl_->stats.fault_injections;
        (void)impl_->pop_error_scopes();
        return false;
    }
    if (impl_->options.fault == Fault::ForceLossBeforeSubmit)
        impl_->device.ForceLoss(wgpu::DeviceLostReason::Unknown, "P1 loss before submit");
    if (impl_->options.fault == Fault::PlantWriteBuffer) {
        constexpr float planted = -123.0f;
        ++impl_->stats.runtime_write_buffer_calls;
        impl_->queue.WriteBuffer(slot->input_buffer, 0, &planted, sizeof(planted));
    }
    auto encoder = impl_->device.CreateCommandEncoder();
    if (!encoder) {
        (void)impl_->pop_error_scopes();
        return false;
    }
    if (impl_->options.fault == Fault::PlantCopyBuffer) {
        ++impl_->stats.runtime_copy_buffer_calls;
        encoder.CopyBufferToBuffer(slot->input_buffer, 0, slot->output_buffer, 0, sizeof(float));
    }
    if (impl_->options.fault == Fault::PlantMapAsync) {
        wgpu::BufferDescriptor control_descriptor{};
        control_descriptor.size = sizeof(float);
        control_descriptor.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst;
        auto control = impl_->device.CreateBuffer(&control_descriptor);
        ++impl_->stats.runtime_map_async_calls;
        control.MapAsync(wgpu::MapMode::Read, 0, sizeof(float),
                         wgpu::CallbackMode::AllowProcessEvents,
                         [](wgpu::MapAsyncStatus, wgpu::StringView) {});
    }
    const bool timestamping = impl_->timestamps_enabled;
    const auto dispatch_pass = [&](const wgpu::ComputePipeline& pass_pipeline,
                                   const wgpu::BindGroup& pass_group, std::uint32_t workgroups,
                                   bool first, bool last) {
        wgpu::ComputePassDescriptor descriptor{};
        wgpu::PassTimestampWrites timestamp_writes{};
        if (timestamping && (first || last)) {
            timestamp_writes.querySet = slot->timestamp_queries;
            timestamp_writes.beginningOfPassWriteIndex = first ? 0 : wgpu::kQuerySetIndexUndefined;
            timestamp_writes.endOfPassWriteIndex = last ? 1 : wgpu::kQuerySetIndexUndefined;
            descriptor.timestampWrites = &timestamp_writes;
        }
        auto pass = encoder.BeginComputePass(&descriptor);
        pass.SetPipeline(pass_pipeline);
        pass.SetBindGroup(0, pass_group);
        pass.DispatchWorkgroups(workgroups);
        pass.End();
    };
    if (convolution != nullptr) {
        const auto& plan = *convolution;
        const auto& groups = plan.slots[slot->index];
        const auto fft_wg = (plan.channels * (plan.fft_size / 2u) + 255u) / 256u;
        const auto spectral_dispatch = [&](const wgpu::ComputePipeline& pipeline,
                                           const wgpu::BindGroup& group, std::uint32_t count,
                                           bool first, bool last) {
            dispatch_pass(pipeline, group, (count + 63u) / 64u, first, last);
        };
        if (plan.spectral_hop) {
            spectral_dispatch(plan.append, groups.append, plan.channels * plan.spectral_hop, true,
                              false);
            spectral_dispatch(plan.window, groups.window, plan.channels * plan.fft_size, false,
                              false);
        }
        for (std::size_t stage = 0; stage < groups.forward.size(); ++stage) {
            dispatch_pass(plan.fft, groups.forward[stage], fft_wg, !plan.spectral_hop && stage == 0,
                          false);
        }
        dispatch_pass(plan.multiply, groups.multiply, (plan.channels * plan.fft_size + 255u) / 256u,
                      false, false);
        for (std::size_t stage = 0; stage < groups.inverse.size(); ++stage) {
            dispatch_pass(plan.fft, groups.inverse[stage], fft_wg, false,
                          !plan.spectral_hop && stage + 1 == groups.inverse.size());
        }
        if (plan.spectral_hop) {
            spectral_dispatch(plan.ola, groups.ola, plan.channels * plan.fft_size, false, false);
            spectral_dispatch(plan.output, groups.output, plan.spectral_hop, false, true);
        }
    } else if (wavenet != nullptr) {
        // One compute pass, no copies: the rings hold the causal history in
        // place, the first layer starts the head sum, each head rechannel seeds
        // the next array, and the final dispatch advances the stream position.
        const auto& plan = *wavenet;
        const auto& groups = plan.slots[slot->index];
        const auto per_sample = (plan.block_size + 63u) / 64u;
        wgpu::ComputePassDescriptor descriptor{};
        wgpu::PassTimestampWrites timestamp_writes{};
        if (timestamping) {
            timestamp_writes.querySet = slot->timestamp_queries;
            timestamp_writes.beginningOfPassWriteIndex = 0;
            timestamp_writes.endOfPassWriteIndex = 1;
            descriptor.timestampWrites = &timestamp_writes;
        }
        auto pass = encoder.BeginComputePass(&descriptor);
        for (std::size_t index = 0; index < plan.arrays.size(); ++index) {
            const auto& array = plan.arrays[index];
            const auto& array_groups = groups.arrays[index];
            pass.SetPipeline(plan.rechannel);
            pass.SetBindGroup(0, array_groups.rechannel);
            pass.DispatchWorkgroups(per_sample);
            const auto layer_groups =
                (plan.block_size + array.samples_per_group - 1u) / array.samples_per_group;
            for (std::uint32_t layer = 0; layer < array.layers; ++layer) {
                pass.SetPipeline(plan.layer);
                pass.SetBindGroup(0, array_groups.layers[layer]);
                pass.DispatchWorkgroups(layer_groups);
            }
            pass.SetPipeline(plan.head);
            pass.SetBindGroup(0, array_groups.head);
            pass.DispatchWorkgroups(per_sample);
        }
        pass.SetPipeline(plan.scale);
        pass.SetBindGroup(0, groups.scale);
        pass.DispatchWorkgroups(per_sample);
        pass.SetPipeline(plan.advance);
        pass.SetBindGroup(0, plan.advance_group);
        pass.DispatchWorkgroups(1);
        pass.End();
    } else if (a2 != nullptr) {
        wgpu::ComputePassDescriptor descriptor{};
        wgpu::PassTimestampWrites timestamp_writes{};
        if (timestamping) {
            timestamp_writes.querySet = slot->timestamp_queries;
            timestamp_writes.beginningOfPassWriteIndex = 0;
            timestamp_writes.endOfPassWriteIndex = 1;
            descriptor.timestampWrites = &timestamp_writes;
        }
        auto pass = encoder.BeginComputePass(&descriptor);
        pass.SetPipeline(a2->pipeline);
        const auto binding =
            std::find_if(a2->slots.begin(), a2->slots.end(), [&](const auto& candidate) {
                return candidate.physical_slot == slot && candidate.index == slot->index &&
                       candidate.generation == slot->handle_generation && candidate.bind_group;
            });
        if (binding == a2->slots.end()) {
            pass.End();
            (void)impl_->pop_error_scopes();
            return false;
        }
        pass.SetBindGroup(0, binding->bind_group);
        // All frames must share one barrier domain and one position update.
        pass.DispatchWorkgroups(1);
        pass.End();
    } else {
        wgpu::ComputePassDescriptor descriptor{};
        wgpu::PassTimestampWrites timestamp_writes{};
        if (timestamping) {
            timestamp_writes.querySet = slot->timestamp_queries;
            timestamp_writes.beginningOfPassWriteIndex = 0;
            timestamp_writes.endOfPassWriteIndex = 1;
            descriptor.timestampWrites = &timestamp_writes;
        }
        auto pass = encoder.BeginComputePass(&descriptor);
        pass.SetPipeline(impl_->pipeline);
        pass.SetBindGroup(0, slot->bind_group);
        const auto samples =
            std::min(slot->input_logical_bytes, slot->output_logical_bytes) / sizeof(float);
        pass.DispatchWorkgroups(static_cast<std::uint32_t>((samples + 63) / 64));
        if (impl_->options.fault == Fault::InvalidCommandAfterSubmit)
            pass.DispatchWorkgroups(std::numeric_limits<std::uint32_t>::max());
        pass.End();
    }
    const bool staged = impl_->options.storage_kind == StorageKind::Staged;
    if (staged) {
        ++impl_->stats.runtime_copy_buffer_calls;
        encoder.CopyBufferToBuffer(slot->output_buffer, 0, slot->readback_buffer, 0,
                                   slot->output_logical_bytes);
    }
    if (timestamping) {
        encoder.ResolveQuerySet(slot->timestamp_queries, 0, 2, slot->timestamp_resolve, 0);
        encoder.CopyBufferToBuffer(slot->timestamp_resolve, 0, slot->timestamp_readback, 0,
                                   2u * sizeof(std::uint64_t));
    }
    auto commands = encoder.Finish();
    if (!commands) {
        (void)impl_->pop_error_scopes();
        return false;
    }

    auto& submission = slot->submission;
    ++submission.generation;
    if (!submission.tracker.begin(
            submission.generation,
            impl_->uncaptured_error_generation.load(std::memory_order_acquire), staged)) {
        (void)impl_->pop_error_scopes();
        return false;
    }
    submission.queue.store(0, std::memory_order_release);
    submission.scope.store(0, std::memory_order_release);
    submission.scopes_pending.store(3, std::memory_order_release);
    submission.scope_error.store(false, std::memory_order_release);
    submission.validation_error.store(false, std::memory_order_release);
    submission.queue_consumed = false;
    submission.scope_consumed = false;
    submission.readback.store(0, std::memory_order_release);
    submission.readback_future = {};
    submission.readback_consumed = false;
    submission.timestamp.store(timestamping ? 0 : 1, std::memory_order_release);
    submission.timestamp_future = {};
    submission.timestamp_consumed = !timestamping;
    submission.timestamp_available = false;
    submission.timestamp_elapsed_ns = 0;
    for (auto& completed : submission.scope_completed)
        completed.store(false, std::memory_order_release);
    for (auto& future : submission.scope_futures)
        future = {};
    for (unsigned index = 0; index < submission.scope_callbacks.size(); ++index)
        submission.scope_callbacks[index] = {&submission, index};
    submission.token = token;
    submission.a2_block = use_a2;
    submission.inbox = std::move(terminal_inbox);
    submission.pending_terminal.reset();
    submission.forced_queue_result = impl_->options.fault == Fault::SyntheticQueueError       ? 3
                                     : impl_->options.fault == Fault::SyntheticQueueCancelled ? 2
                                                                                              : 0;
    // A2 fault probes must leave the other accepted slot genuinely successful.
    if (use_a2 && slot->index != impl_->options.fault_slot)
        submission.forced_queue_result = 0;
    submission.held_busy_claim.reset();
    submission.held_busy_released = false;

    if (staged) {
        ++impl_->stats.runtime_write_buffer_calls;
        impl_->queue.WriteBuffer(slot->input_buffer, 0, slot->input, slot->input_logical_bytes);
    }
    if (use_a2 && impl_->options.fault_slot == slot->index &&
        (impl_->options.fault == Fault::RejectA2Dispatch ||
         impl_->options.fault == Fault::RejectA2DispatchDeferred)) {
        // Invalidate the actual command after encoding. The rejected block
        // cannot update history, while the other slot still executes normally.
        slot->input_buffer.Destroy();
        ++impl_->stats.fault_injections;
    }
    impl_->queue.Submit(1, &commands);
    submission.accepted = true;
    const bool hold_scope = use_a2 && impl_->options.fault == Fault::HoldLastA2SubmissionScope &&
                            impl_->options.fault_slot == slot->index;
    if (hold_scope || (use_a2 && impl_->options.fault == Fault::InvalidCommandAfterSubmit &&
                       impl_->options.fault_slot == slot->index)) {
        // Reject an unaligned clear through the active validation scope only.
        // This auxiliary encoder is never submitted. The real queue work
        // succeeds, so its status cannot stand in for the scope result.
        auto invalid = impl_->device.CreateCommandEncoder();
        invalid.ClearBuffer(slot->input_buffer, 1, sizeof(float));
        (void)invalid.Finish();
        ++impl_->stats.fault_injections;
    }
    if (timestamping) {
        ++impl_->stats.timestamp_submissions;
        submission.timestamp_future = slot->timestamp_readback.MapAsync(
            wgpu::MapMode::Read, 0, 2u * sizeof(std::uint64_t), Impl::callback_mode(),
            [](wgpu::MapAsyncStatus status, wgpu::StringView, Impl::Submission* state) {
                const int value = status == wgpu::MapAsyncStatus::Success             ? 1
                                  : status == wgpu::MapAsyncStatus::CallbackCancelled ? 2
                                                                                      : 3;
                state->timestamp.store(value, std::memory_order_release);
            },
            &submission);
    }
    if (staged) {
        ++impl_->stats.runtime_map_async_calls;
        submission.readback_future = slot->readback_buffer.MapAsync(
            wgpu::MapMode::Read, 0, slot->output_logical_bytes, Impl::callback_mode(),
            [](wgpu::MapAsyncStatus status, wgpu::StringView, Impl::Submission* state) {
                const int value = status == wgpu::MapAsyncStatus::Success             ? 1
                                  : status == wgpu::MapAsyncStatus::CallbackCancelled ? 2
                                                                                      : 3;
                state->readback.store(value, std::memory_order_release);
            },
            &submission);
        if (impl_->options.fault == Fault::CancelReadbackMapping &&
            impl_->options.fault_slot == slot->index) {
            ++impl_->stats.fault_injections;
            slot->readback_buffer.Unmap();
        } else if (use_a2 && impl_->options.fault == Fault::CancelA2ReadbackBeforeQueue &&
                   impl_->options.fault_slot == slot->index) {
            // Dispatch a real cancellation before registering queue or scope
            // callbacks. Count only a witnessed failure in this ordering.
            slot->readback_buffer.Unmap();
            impl_->process_events();
            if (submission.readback.load(std::memory_order_acquire) > 1) {
                impl_->refresh(*slot, false);
                ++impl_->stats.fault_injections;
            }
        }
    }
    if (impl_->options.fault == Fault::ForceLossBetweenSubmitAndCompletionRegistration)
        impl_->device.ForceLoss(wgpu::DeviceLostReason::Unknown,
                                "P1 loss before completion registration");
    submission.queue_future = impl_->queue.OnSubmittedWorkDone(
        Impl::callback_mode(),
        [](wgpu::QueueWorkDoneStatus status, wgpu::StringView, Impl::Submission* state) {
            const int value = state->forced_queue_result != 0 ? state->forced_queue_result
                              : status == wgpu::QueueWorkDoneStatus::Success           ? 1
                              : status == wgpu::QueueWorkDoneStatus::CallbackCancelled ? 2
                                                                                       : 3;
            state->queue.store(value, std::memory_order_release);
        },
        &submission);
    if (impl_->options.fault == Fault::ForceLossAfterCompletionRegistration &&
        (!use_a2 || impl_->options.fault_slot == slot->index))
        impl_->device.ForceLoss(wgpu::DeviceLostReason::Unknown,
                                "P1 loss after completion registration");
    for (unsigned index = 0; index < 3; ++index) {
        // Under the test fault the final real callback is released by drain().
        // The validation callback can report failure while that scope is pending.
        submission.scope_futures[index] = impl_->device.PopErrorScope(
            hold_scope && index == 2 ? wgpu::CallbackMode::WaitAnyOnly : Impl::callback_mode(),
            [](wgpu::PopErrorScopeStatus status, wgpu::ErrorType type, wgpu::StringView,
               Impl::Submission::ScopeCallback* callback) {
                auto* state = callback->submission;
                const bool clean = status == wgpu::PopErrorScopeStatus::Success &&
                                   type == wgpu::ErrorType::NoError;
                if (!clean)
                    state->scope_error.store(true, std::memory_order_release);
                if (status == wgpu::PopErrorScopeStatus::Success &&
                    type == wgpu::ErrorType::Validation)
                    state->validation_error.store(true, std::memory_order_release);
                state->scope_completed[callback->index].store(true, std::memory_order_release);
                if (state->scopes_pending.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    state->scope.store(state->scope_error.load(std::memory_order_acquire) ? 2 : 1,
                                       std::memory_order_release);
                }
            },
            &submission.scope_callbacks[index]);
    }
    if (impl_->options.fault == Fault::PoisonAfterSubmit &&
        impl_->options.fault_slot == slot->index) {
        impl_->uncaptured_error_generation.fetch_add(1, std::memory_order_release);
    }
    return true;
}

void DawnSharedIoProvider::poll() noexcept {
    service_until(0);
}

void DawnSharedIoProvider::service_until(std::uint64_t deadline_ns) noexcept {
    if (!impl_)
        return;
    const auto service_started = std::chrono::steady_clock::now();
    ++impl_->stats.service_calls;
    const auto now = std::chrono::steady_clock::now();
    const auto max_ns = static_cast<std::uint64_t>(std::chrono::nanoseconds::max().count());
    const auto deadline =
        deadline_ns == 0 || deadline_ns > max_ns
            ? now
            : std::chrono::steady_clock::time_point(std::chrono::nanoseconds(deadline_ns));
    (void)impl_->wait_for_queue_callbacks(deadline);
    for (auto* slot : impl_->slots) {
        if ((impl_->options.fault == Fault::DelayCompletion ||
             impl_->options.fault == Fault::RejectA2DispatchDeferred) &&
            impl_->options.fault_slot == slot->index) {
            continue;
        }
        if (impl_->options.fault == Fault::RetireAfterReadbackSuccess &&
            impl_->options.fault_slot == slot->index && slot->submission.accepted &&
            !slot->retired) {
            // Hold all owner consumption until the real map-success callback;
            // retire the handle before refresh can consume any callback evidence.
            if (slot->submission.readback.load(std::memory_order_acquire) != 1)
                continue;
            auto resources = impl_->lifecycle_resources(*slot);
            retire_slot(resources);
            ++impl_->stats.fault_injections;
        }
        impl_->refresh(*slot, false);
    }
    impl_->stats.service_wall_ns +=
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now() - service_started)
                                       .count());
}

bool DawnSharedIoProvider::drain() noexcept {
    if (!impl_)
        return true;
    impl_->accepting = false;
    ++impl_->stats.drain_calls;
    if (impl_->options.fault == Fault::FirstDrainFailure && !impl_->drain_fault_consumed) {
        impl_->drain_fault_consumed = true;
        impl_->reusable = false;
        ++impl_->stats.failed_drains;
        ++impl_->stats.fault_injections;
        return false;
    }
    const auto deadline = impl_->drain_deadline();
    impl_->fence_a2_history();
    const bool callbacks_settled = impl_->pump_until_completion(
        [&] {
            if (impl_->reset_pending() || !impl_->a2_history_settled())
                return false;
            if (impl_->a2 && impl_->a2->position_map) {
                auto& map = *impl_->a2->position_map;
                // Pair with the map callback's release-store before dropping
                // the buffer or allowing a new A2 operation.
                const auto status = map.status.load(std::memory_order_acquire);
                if (status == 0)
                    return false;
                if (status == 1)
                    map.readback.Unmap();
                impl_->a2->position_map.reset();
            }
            for (const auto* slot : impl_->slots) {
                if (impl_->options.fault == Fault::HoldLastA2SubmissionScope &&
                    impl_->options.fault_slot == slot->index && slot->submission.accepted &&
                    slot->submission.a2_block &&
                    !slot->submission.scope_completed[2].load(std::memory_order_acquire)) {
                    wgpu::FutureWaitInfo last{slot->submission.scope_futures[2], false};
                    (void)impl_->instance.WaitAny(1, &last, 0);
                }
                if (slot->submission.accepted &&
                    (slot->submission.queue.load(std::memory_order_acquire) == 0 ||
                     slot->submission.scope.load(std::memory_order_acquire) == 0 ||
                     (impl_->timestamps_enabled &&
                      slot->submission.timestamp.load(std::memory_order_acquire) == 0) ||
                     (impl_->options.storage_kind == StorageKind::Staged &&
                      slot->submission.readback.load(std::memory_order_acquire) == 0))) {
                    return false;
                }
                if (slot->retired &&
                    ((slot->input_disposal_expected &&
                      !slot->input_disposal.observed.load(std::memory_order_acquire)) ||
                     (slot->output_disposal_expected &&
                      !slot->output_disposal.observed.load(std::memory_order_acquire)))) {
                    return false;
                }
            }
            return true;
        },
        deadline);
    // A cancelled or failed callback is terminal, but cannot prove quiescence.
    const bool physically_drained =
        callbacks_settled &&
        impl_->a2_history.load(std::memory_order_acquire) == Impl::HistoryFence::Idle;
    // On timeout even a clean, unconsumed readback must stay quarantined.
    // Only the bounded publication pass below can transfer any terminal.
    if (!physically_drained) {
        ++impl_->stats.failed_drains;
        // A deadline is not retirement evidence. Destroying the device asks
        // Dawn to close finite in-flight work, but ownership remains pinned
        // until a later drain observes every callback and disposal.
        impl_->reusable = false;
        if (!impl_->device_destroyed) {
            impl_->device.Destroy();
            impl_->device_destroyed = true;
            impl_->instance.ProcessEvents();
        }
        return false;
    }
    // Each scope callback owns its batch and never touches provider storage.
    // Collect late ones for a bounded time, but never pin memory for them.
    // The provider cannot resume while one is still missing.
    const auto drained_at = std::chrono::steady_clock::now();
    impl_->pump_until(
        [&] { return impl_->error_scopes->remaining.load(std::memory_order_acquire) == 0; },
        drained_at + std::min<std::chrono::nanoseconds>(kScopeGrace, (deadline - drained_at) / 2));

    const bool terminals_published = impl_->pump_until_completion(
        [&] {
            // Physical slots may be in reverse stream order. A published
            // terminal can unblock a slot already visited in this pass.
            // Back off only when no terminal was published.
            bool pending, published;
            do {
                pending = published = false;
                for (auto* slot : impl_->slots) {
                    if (!slot->submission.accepted)
                        continue;
                    if (std::chrono::steady_clock::now() >= deadline)
                        return false;
                    impl_->refresh(*slot, true, deadline);
                    if (slot->submission.accepted)
                        pending = true;
                    else
                        published = true;
                }
            } while (pending && published && std::chrono::steady_clock::now() < deadline);
            return !pending;
        },
        deadline);
    if (!terminals_published) {
        ++impl_->stats.failed_drains;
        impl_->reusable = false;
        if (!impl_->device_destroyed) {
            impl_->device.Destroy();
            impl_->device_destroyed = true;
            impl_->instance.ProcessEvents();
        }
        return false;
    }

    bool poisoned = impl_->device_lost.load(std::memory_order_acquire) ||
                    impl_->uncaptured_error_generation.load(std::memory_order_acquire) != 0;
    for (const auto* slot : impl_->slots) {
        if (!slot->submission.accepted)
            continue;
        poisoned = poisoned || slot->submission.queue.load(std::memory_order_acquire) != 1 ||
                   slot->submission.scope.load(std::memory_order_acquire) != 1;
    }
    if (poisoned) {
        impl_->reusable = false;
        if (!impl_->device_destroyed) {
            impl_->device.Destroy();
            impl_->device_destroyed = true;
            impl_->instance.ProcessEvents();
        }
    }
    if (std::chrono::steady_clock::now() >= deadline) {
        ++impl_->stats.failed_drains;
        impl_->reusable = false;
        return false;
    }
    // A clean drain is also the provider's quiescent resume boundary. The
    // arena owns epoch/slot retirement and will reject new submissions while
    // it is retiring; once it explicitly reprimes, retaining these prepared
    // Dawn resources is safe and avoids rebuilding resident model state.
    if (impl_->reusable && !impl_->device_destroyed &&
        !impl_->device_lost.load(std::memory_order_acquire))
        impl_->accepting = true;
    return physically_drained;
}

void DawnSharedIoProvider::set_drain_budget_ns(std::uint64_t budget_ns) noexcept {
    if (impl_)
        impl_->options.drain_budget_ns = budget_ns;
}

bool DawnSharedIoProvider::device_lost() const noexcept {
    return impl_ &&
           (impl_->device_destroyed || impl_->device_lost.load(std::memory_order_acquire) ||
            native_device_lost(impl_->device));
}

bool DawnSharedIoProvider::can_resume_after_drain() const noexcept {
    if (!impl_ || !impl_->reusable || !impl_->accepting || impl_->device_destroyed ||
        impl_->reset_pending() ||
        impl_->error_scopes->remaining.load(std::memory_order_acquire) != 0 ||
        (impl_->a2 && (a2_failed() || impl_->a2->position_map)) || device_lost())
        return false;
    for (const auto* slot : impl_->slots) {
        if (slot == nullptr || slot->submission.accepted)
            return false;
    }
    return true;
}

std::uint32_t DawnSharedIoProvider::alignment() const noexcept {
    return impl_ ? impl_->alignment : 0;
}

std::uint64_t DawnSharedIoProvider::proc_table_install_count() const noexcept {
    auto& bootstrap = proc_bootstrap();
    std::lock_guard lock(bootstrap.mutex);
    return bootstrap.installs;
}

DawnSharedIoProvider::Stats DawnSharedIoProvider::stats() const noexcept {
    if (!impl_)
        return Stats{};
    auto result = impl_->stats;
    result.pending_error_scopes = impl_->error_scopes->remaining.load(std::memory_order_acquire);
    result.captured_validation_errors =
        impl_->error_scopes->validation_errors.load(std::memory_order_relaxed);
    result.uncaptured_error_generation =
        impl_->uncaptured_error_generation.load(std::memory_order_acquire);
    // The callback stores both values before its release-store of device_lost,
    // so they are read only once that flag is observed and are never torn.
    if (impl_->device_lost.load(std::memory_order_acquire)) {
        result.device_lost_callback_ns =
            impl_->device_lost_callback_ns.load(std::memory_order_relaxed);
        result.device_lost_reason = impl_->device_lost_reason.load(std::memory_order_relaxed);
    }
    return result;
}

DawnSharedIoProvider::CompletionPolicy DawnSharedIoProvider::completion_policy() const noexcept {
    return impl_ ? impl_->completion_policy : CompletionPolicy::ProcessEvents;
}

DawnSharedIoProvider::AdapterIdentity DawnSharedIoProvider::adapter_identity() const {
    return impl_ ? impl_->adapter_identity : AdapterIdentity{};
}

SharedIoProviderIdentity DawnSharedIoProvider::provider_identity() const noexcept {
    SharedIoProviderIdentity identity;
    if (!impl_)
        return identity;
    try {
        const auto& adapter = impl_->adapter_identity;
        identity.provider = GpuAudioProvider::Dawn;
        identity.provider_revision = dawn_revision();
        identity.adapter_name = adapter.name;
        identity.adapter_backend = adapter.backend;
        identity.adapter_vendor_id = adapter.vendor_id;
        identity.adapter_device_id = adapter.device_id;
        identity.native_runtime_name = adapter.native_runtime_name;
        identity.native_runtime_backend = adapter.native_runtime_backend;
        identity.native_runtime_registry_id = adapter.native_runtime_registry_id;
        identity.native_runtime_device_id = adapter.native_runtime_device_id;
        identity.authenticated =
            !identity.provider_revision.empty() && !identity.adapter_name.empty() &&
            !identity.adapter_backend.empty() && identity.adapter_vendor_id != 0;
        identity.native_runtime_authenticated =
            identity.authenticated && !adapter.native_runtime_revision.empty() &&
            !identity.native_runtime_name.empty() && identity.native_runtime_registry_id != 0 &&
            same_backend(identity.native_runtime_backend, identity.adapter_backend);
    } catch (...) {
        return {};
    }
    return identity;
}

SharedIoProviderCapabilities DawnSharedIoProvider::provider_capabilities() const noexcept {
    SharedIoProviderCapabilities capabilities;
    if (!impl_)
        return capabilities;
    capabilities.imported_host_pointer =
        impl_->options.storage_kind == StorageKind::ImportedHostPointer;
    // The provider serializes queue submission and terminal publication; the
    // causal program owns model/state ordering above this transport seam.
    capabilities.ordered_causal_state = true;
    capabilities.completion_service = true;
    capabilities.gpu_timestamps = impl_->timestamps_enabled;
    return capabilities;
}

bool DawnSharedIoProvider::reconfigure_storage_kind(StorageKind kind) noexcept {
    if (!impl_ || !impl_->accepting || !impl_->reusable || !impl_->slots.empty() ||
        impl_->convolution || impl_->wavenet || impl_->a2 || device_lost() ||
        impl_->uncaptured_error_generation.load(std::memory_order_acquire) != 0 ||
        (kind != StorageKind::ImportedHostPointer && kind != StorageKind::Staged) ||
        (impl_->timestamps_enabled && kind == StorageKind::ImportedHostPointer))
        return false;
    impl_->options.storage_kind = kind;
    return true;
}

DawnSharedIoProvider::StorageKind DawnSharedIoProvider::storage_kind() const noexcept {
    return impl_ ? impl_->options.storage_kind : StorageKind::ImportedHostPointer;
}

std::uint64_t DawnSharedIoProvider::device_owner_generation() const noexcept {
    return impl_ ? impl_->device_owner_generation : 0;
}

std::shared_ptr<const bool> DawnSharedIoProvider::alive() const noexcept {
    return impl_ ? impl_->alive : nullptr;
}

std::uint64_t DawnSharedIoProvider::a2_program_generation() const noexcept {
    return impl_ && impl_->a2 ? impl_->a2->generation : 0;
}

bool DawnSharedIoProvider::timestamps_enabled() const noexcept {
    return impl_ && impl_->timestamps_enabled;
}

std::optional<DawnSharedIoProvider::GpuTimestamp>
DawnSharedIoProvider::gpu_timestamp(const SlotToken& token) const noexcept {
    if (!impl_ || !impl_->timestamps_enabled)
        return std::nullopt;
    for (const auto* slot : impl_->slots) {
        if (slot == nullptr || slot->submission.token != token ||
            !slot->submission.timestamp_available)
            continue;
        return GpuTimestamp{token, slot->submission.timestamp_elapsed_ns};
    }
    return std::nullopt;
}

bool DawnSharedIoProvider::gpu_elapsed_ns(SlotToken token, std::uint64_t& elapsed) const noexcept {
    const auto timestamp = gpu_timestamp(token);
    if (!timestamp)
        return false;
    elapsed = timestamp->elapsed_ns;
    return true;
}

} // namespace pulp::gpu_audio::detail

namespace pulp::gpu_audio::detail {

void ensure_dawn_shared_io_provider_linked() noexcept {}

GpuAdapterFacts probe_adapter_facts() {
    GpuAdapterFacts facts;
    std::string reason;
    if (!install_exact_proc_table({}, nullptr, reason))
        return facts;
    try {
        wgpu::InstanceDescriptor instance_descriptor{};
#if defined(PULP_GPU_AUDIO_DAWN_FROM_PROVIDER)
        wgpu::Instance instance = wgpu::CreateInstance(&instance_descriptor);
#else
        dawn::native::Instance native_instance(
            reinterpret_cast<const WGPUInstanceDescriptor*>(&instance_descriptor));
        wgpu::Instance instance(native_instance.Get());
#endif
        if (!instance)
            return facts;
        facts.queried = true;
        // The same request GpuCompute's standalone device makes, including the
        // hosted software-adapter opt-in, so the facts describe that adapter.
        wgpu::RequestAdapterOptions options{};
        options.powerPreference = wgpu::PowerPreference::HighPerformance;
        if (const auto* value = std::getenv("PULP_GPU_SOFTWARE_ADAPTER")) {
            const std::string_view text(value);
            options.forceFallbackAdapter =
                text == "1" || text == "true" || text == "TRUE" || text == "on" || text == "ON";
        }
        struct Request {
            std::atomic<bool> done{false};
            wgpu::Adapter adapter;
        };
        auto request = std::make_shared<Request>();
        instance.RequestAdapter(
            &options, wgpu::CallbackMode::AllowProcessEvents,
            [request](wgpu::RequestAdapterStatus status, wgpu::Adapter result, wgpu::StringView) {
                if (status == wgpu::RequestAdapterStatus::Success)
                    request->adapter = std::move(result);
                request->done.store(true, std::memory_order_release);
            });
        // A bounded wait: an adapter request that has not resolved in this
        // time is reported as no adapter rather than stalling the caller.
        constexpr auto kAdapterProbeLimit = std::chrono::seconds(2);
        const auto deadline = std::chrono::steady_clock::now() + kAdapterProbeLimit;
        while (!request->done.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            instance.ProcessEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!request->adapter)
            return facts;
        wgpu::AdapterInfo info{};
        if (request->adapter.GetInfo(&info) != wgpu::Status::Success ||
            info.backendType == wgpu::BackendType::Null ||
            info.backendType == wgpu::BackendType::Undefined)
            return facts;
        facts.adapter_found = true;
        facts.backend = backend_name(info.backendType);
        switch (info.adapterType) {
        case wgpu::AdapterType::DiscreteGPU:
            facts.adapter_type = "discrete-gpu";
            break;
        case wgpu::AdapterType::IntegratedGPU:
            facts.adapter_type = "integrated-gpu";
            break;
        case wgpu::AdapterType::CPU:
            facts.adapter_type = "cpu";
            break;
        default:
            facts.adapter_type = "unknown";
            break;
        }
        facts.is_fallback_adapter = render::detail::is_software_adapter(
            info.adapterType == wgpu::AdapterType::CPU, info.vendorID, info.deviceID);
        if (facts.is_fallback_adapter)
            facts.adapter_type = "cpu";
        wgpu::Limits limits{};
        if (request->adapter.GetLimits(&limits) == wgpu::Status::Success) {
            facts.max_storage_buffer_binding_size = limits.maxStorageBufferBindingSize;
            facts.max_compute_workgroup_size_x = limits.maxComputeWorkgroupSizeX;
            facts.max_compute_invocations_per_workgroup = limits.maxComputeInvocationsPerWorkgroup;
        }
    } catch (...) {
        facts.adapter_found = false;
    }
    return facts;
}

std::string DawnSharedIoProvider::linked_dawn_revision() {
#if defined(PULP_GPU_RUNTIME)
    return gpu_runtime::native_dawn_revision();
#else
    return revision(dawn::native::GetProcs().version);
#endif
}

std::string DawnSharedIoProvider::dawn_revision() const {
    return revision(dawn::kDawnVersion.data());
}
} // namespace pulp::gpu_audio::detail
