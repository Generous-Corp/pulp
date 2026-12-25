#pragma once

#include <string_view>

namespace pulp::gpu_audio::detail {

// Private source kept beside the scalar oracle until the Dawn bind-group and
// completion wiring is added. It deliberately contains no public API claims.
inline constexpr std::string_view kA2Wgsl = R"WGSL(
struct Params { block_size: u32, channels: u32, position: u32, layer: u32 };
@group(0) @binding(0) var<storage, read> input: array<f32>;
@group(0) @binding(1) var<storage, read_write> output: array<f32>;
@group(0) @binding(2) var<storage, read> weights: array<f32>;
@group(0) @binding(3) var<uniform> params: Params;

fn leaky_relu(x: f32) -> f32 { return select(0.01 * x, x, x >= 0.0); }

@compute @workgroup_size(64)
fn a2_layer(@builtin(global_invocation_id) id: vec3<u32>) {
    if (id.x >= params.block_size) { return; }
    // The provider specialization supplies the layer ring bindings and exact
    // offsets. This kernel is the minimal per-frame A2 operation contract.
    let x = input[id.x];
    output[id.x] = leaky_relu(x * weights[0]);
}
)WGSL";

} // namespace pulp::gpu_audio::detail
