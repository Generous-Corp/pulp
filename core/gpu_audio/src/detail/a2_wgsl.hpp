#pragma once

#include "shared_io_a2_spec.hpp"

#include <bit>
#include <optional>
#include <string_view>
#include <vector>

namespace pulp::gpu_audio::detail {

// Correctness probe layout. Each stream owns its storage, with one ring per
// layer and the causal output head. A later realtime program may parallelize
// the layer dispatches while retaining the same serialized weights.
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

// A deliberately serial GPU correctness probe. It exercises the entire model
// and resident state with a single invocation; it is not a realtime kernel.
inline constexpr std::string_view kA2Wgsl = R"WGSL(
@group(0) @binding(0) var<storage, read> input_data: array<f32>;
@group(0) @binding(1) var<storage, read_write> output_data: array<f32>;
@group(0) @binding(2) var<storage, read> weights: array<f32>;
// params[2] is the device-resident sample position. Every accepted block
// advances it after the serial causal pass, so history remains persistent
// across slot submissions without a host readback or write on the audio path.
@group(0) @binding(3) var<storage, read_write> params: array<u32>;
@group(0) @binding(4) var<storage, read_write> history: array<f32>;

fn leaky_relu(x: f32) -> f32 { return max(x, 0.01 * x); }

@compute @workgroup_size(1)
fn main() {
    let c = params[1];
    for (var frame = 0u; frame < params[0]; frame++) {
        let x = input_data[frame];
        let position = params[2] + frame;
        var previous: array<f32, 8>;
        var sum: array<f32, 8>;
        for (var ch = 0u; ch < c; ch++) {
            previous[ch] = x * weights[ch];
            sum[ch] = 0.0;
        }
        for (var layer = 0u; layer < 23u; layer++) {
            let p = 7u + 5u * layer;
            let k = params[p];
            let d = params[p + 1u];
            let offset = params[p + 2u];
            let base = params[p + 3u];
            let mask = params[p + 4u];
            for (var ch = 0u; ch < c; ch++) {
                history[base + (position & mask) * c + ch] = previous[ch];
            }
            let biases = offset + c*c*k;
            var activation: array<f32, 8>;
            for (var o = 0u; o < c; o++) {
                var v = weights[biases + o];
                for (var t = 0u; t < k; t++) {
                    let past = (position - (k - 1u - t)*d) & mask;
                    for (var i = 0u; i < c; i++) {
                        v += history[base + past*c + i] * weights[offset + (o*c+i)*k+t];
                    }
                }
                activation[o] = leaky_relu(v + x*weights[biases+c+o]);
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
        let head = params[3];
        let head_mask = params[4];
        let head_weights = params[5];
        for (var ch = 0u; ch < c; ch++) {
            history[head + (position & head_mask)*c + ch] = sum[ch];
        }
        var y = weights[head_weights + 16u*c];
        for (var t = 0u; t < 16u; t++) {
            let past = (position - (15u-t)) & head_mask;
            for (var i = 0u; i < c; i++) {
                y += history[head + past*c+i]*weights[head_weights+i*16u+t];
            }
        }
        output_data[frame] = y*weights[params[6]];
    }
    params[2] = params[2] + params[0];
}
)WGSL";

} // namespace pulp::gpu_audio::detail
