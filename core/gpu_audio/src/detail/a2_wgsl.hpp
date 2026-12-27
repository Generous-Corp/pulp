#pragma once

#include "shared_io_a2_spec.hpp"

#include <bit>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pulp::gpu_audio::detail {

// Each layer owns disjoint columns for the entire block and its oldest
// reachable input. Publishing a whole tile cannot overwrite a live tap.
struct A2ShaderPlan {
    std::vector<std::uint32_t> params;
    std::uint32_t state_samples = 0;
};

inline std::optional<A2ShaderPlan> make_a2_shader_plan(const A2ProgramSpec& spec) {
    if (!validate_a2_spec(spec).accepted())
        return std::nullopt;
    const auto c = a2_channels(spec.kind);
    A2ShaderPlan plan;
    // block, channels, position, head base, head mask, head weights, scale
    plan.params = {spec.block_size, c, 0, 0, 0, spec.offsets.head, spec.offsets.scale};
    for (std::size_t layer = 0; layer < kA2LayerCount; ++layer) {
        const auto columns =
            std::bit_ceil((spec.kernels[layer] - 1u) * spec.dilations[layer] + spec.block_size);
        plan.params.insert(plan.params.end(),
                           {spec.kernels[layer], spec.dilations[layer], spec.offsets.layers[layer],
                            plan.state_samples, columns - 1u});
        plan.state_samples += columns * c;
    }
    const auto head_columns = std::bit_ceil(15u + spec.block_size);
    plan.params[3] = plan.state_samples;
    plan.params[4] = head_columns - 1u;
    plan.state_samples += head_columns * c;
    return plan;
}

// One workgroup owns the stream. Every lane, including padding in the last
// tile, reaches the storage barriers. A layer publishes only its input ring,
// so no later layer can race its readers. Tiles advance in causal order.
inline constexpr std::string_view kA2Wgsl = R"WGSL(
@group(0) @binding(0) var<storage, read> input_data: array<f32>;
@group(0) @binding(1) var<storage, read_write> output_data: array<f32>;
@group(0) @binding(2) var<storage, read> weights: array<f32>;
// params[2] is the device-resident sample position. Every accepted block
// advances it once per dispatch, so history remains persistent
// across slot submissions without a host readback or write on the audio path.
@group(0) @binding(3) var<storage, read_write> params: array<u32>;
@group(0) @binding(4) var<storage, read_write> history: array<f32>;

fn leaky_relu(x: f32) -> f32 { return max(x, 0.01 * x); }

const tile_size: u32 = 64u;

@compute @workgroup_size(tile_size)
fn main(@builtin(local_invocation_index) lane: u32) {
    let start = params[2];
    for (var tile = 0u; tile < frames; tile += tile_size) {
        let frame = tile + lane;
        let valid = frame < frames;
        let position = start + frame;
        var x = 0.0;
        var previous: array<f32, c>;
        var sum: array<f32, c>;
        if (valid) {
            x = input_data[frame];
            for (var ch = 0u; ch < c; ch++) {
                previous[ch] = x * weights[ch];
            }
        }
        for (var layer = 0u; layer < 23u; layer++) {
            let p = 7u + 5u * layer;
            let k = params[p];
            let d = params[p + 1u];
            let offset = params[p + 2u];
            let base = params[p + 3u];
            let mask = params[p + 4u];
            if (valid) {
                for (var ch = 0u; ch < c; ch++) {
                    history[base + (position & mask) * c + ch] = previous[ch];
                }
            }
            storageBarrier();
            if (valid) {
                let biases = offset + c*c*k;
                var activation: array<f32, c>;
                for (var o = 0u; o < c; o++) {
                    activation[o] = weights[biases + o];
                }
                // Share each history load across outputs while preserving
                // the reference's oldest-tap-first accumulation order.
                for (var t = 0u; t < k; t++) {
                    let past = (position - (k - 1u - t)*d) & mask;
                    for (var i = 0u; i < c; i++) {
                        let sample = history[base + past*c + i];
                        for (var o = 0u; o < c; o++) {
                            activation[o] += sample * weights[offset + (o*c+i)*k+t];
                        }
                    }
                }
                for (var o = 0u; o < c; o++) {
                    activation[o] = leaky_relu(activation[o] + x*weights[biases+c+o]);
                    sum[o] += activation[o];
                }
                let residual = biases + 2u*c;
                for (var o = 0u; o < c; o++) {
                    var v = weights[residual+c*c+o];
                    for (var i = 0u; i < c; i++) {
                        v += activation[i] * weights[residual+o*c+i];
                    }
                    previous[o] += v;
                }
            }
        }
        let head = params[3];
        let head_mask = params[4];
        let head_weights = params[5];
        if (valid) {
            for (var ch = 0u; ch < c; ch++) {
                history[head + (position & head_mask)*c + ch] = sum[ch];
            }
        }
        storageBarrier();
        if (valid) {
            var y = weights[head_weights + 16u*c];
            for (var t = 0u; t < 16u; t++) {
                let past = (position - (15u-t)) & head_mask;
                for (var i = 0u; i < c; i++) {
                    y += history[head + past*c+i]*weights[head_weights+i*16u+t];
                }
            }
            output_data[frame] = y*weights[params[6]];
        }
    }
    // All lanes captured start before the first storage barrier.
    if (lane == 0u) {
        params[2] = start + frames;
    }
}
)WGSL";

// Specialize the private arrays for Lite and Full at prepare time. A constant
// tile loop bound also makes uniform barrier control flow explicit to WGSL.
// Invalid model metadata has no shader specialization.
inline std::string a2_shader_source(const A2ProgramSpec& spec) {
    if (!validate_a2_spec(spec).accepted())
        return {};
    std::string source = "const c: u32 = " + std::to_string(a2_channels(spec.kind)) +
                         "u; const frames: u32 = " + std::to_string(spec.block_size) + "u;\n";
    source += kA2Wgsl;
    return source;
}

} // namespace pulp::gpu_audio::detail
