#pragma once

#include "shared_io_wavenet_spec.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace pulp::gpu_audio::detail {

// Only the mono NAM streaming backend sets nam_manifest, after checking
// the metadata and validating the tanh descriptor. The two exact dilation
// schedules imply 4092 causal samples. Do not specialize other WaveNets.
inline bool is_standard_nam_a1(const WavenetProgramSpec& spec) noexcept {
    if (!spec.nam_manifest || spec.stream_instances != 1 || spec.arrays.size() != 2)
        return false;
    const auto& first = spec.arrays[0];
    const auto& second = spec.arrays[1];
    constexpr std::array<std::uint32_t, 10> kStandardDilations{1,  2,  4,   8,   16,
                                                               32, 64, 128, 256, 512};
    const auto standard_dilations = [&](const WavenetLayerSpec& layer) noexcept {
        return layer.dilations.size() == kStandardDilations.size() &&
               std::equal(layer.dilations.begin(), layer.dilations.end(),
                          kStandardDilations.begin());
    };
    if (!standard_dilations(first) || !standard_dilations(second))
        return false;
    if (!(first.input_size == 1 && first.condition_size == 1 && first.channels == 16 &&
          first.kernel == 3 && first.head_size == 8 && first.gated == 0 && first.head_bias == 0 &&
          second.input_size == 16 && second.condition_size == 1 && second.channels == 8 &&
          second.kernel == 3 && second.head_size == 1 && second.gated == 0 &&
          second.head_bias == 1))
        return false;
    if (!validate_wavenet_spec(spec).accepted())
        return false;
    return std::all_of(spec.weights.begin(), spec.weights.end(),
                       [](float value) noexcept { return std::isfinite(value); });
}

// This is a provider-local pipeline. It has the same bindings as the shared
// layer kernel, but fixes the A1 path to ungated K3 arithmetic and a bounded
// high-accuracy tanh approximation. All other shapes continue to use
// kWavenetLayerWgsl.
inline constexpr const char* kA1WavenetLayerWgsl = R"wgsl(
struct P { C:u32, K:u32, B:u32, dil:u32, Z:u32, gated:u32, in_mask:u32,
           conv_w:u32, conv_b:u32, mix_w:u32, l1_w:u32, l1_b:u32,
           out_mask:u32, S:u32, head_init:u32, wt:u32 };
@group(0) @binding(0) var<storage,read> wts:array<f32>;
@group(0) @binding(1) var<storage,read> ina:array<f32>;
@group(0) @binding(2) var<storage,read_write> outa:array<f32>;
@group(0) @binding(3) var<storage,read> cond:array<f32>;
@group(0) @binding(4) var<storage,read_write> headacc:array<f32>;
@group(0) @binding(5) var<uniform> p:P;
@group(0) @binding(6) var<storage,read> st:array<u32>;
const WG:u32=64u;
var<workgroup> zbuf:array<f32,128>;
var<workgroup> abuf:array<f32,64>;

fn native_tanh(z:f32)->f32 {
  // Above 8, tanh rounds to one of the last five f32 magnitudes.
  // Each threshold is the first f32 >= atanh(1 - (n + 0.5) * 2^-24)
  // for n = 3, 2, 1, 0. Round once, without subtractive cancellation.
  let x=abs(z);
  if (x>=8.0f) {
    let n=select(4u,3u,x>=8.037959099f);
    let m=select(n,2u,x>=8.206194878f);
    let last=select(m,1u,x>=8.461607933f);
    let magnitude=bitcast<f32>(0x3f800000u - select(last,0u,x>=9.010913849f));
    return select(magnitude,-magnitude,z<0.0);
  }
  // exp(-2x) = 2^-k * exp(r), |r| <= log(2)/2. The split log(2)
  // constants retain the low bits of r. Evaluate expm1(r) through r^8,
  // then correct the rounded quotient with its residual.

  let k=round(x*2.8853900817779268f);
  let r0=fma(k,0.693145751953125f,-2.0*x);
  let r=fma(k,1.4286068203094173e-6f,r0);
  let a=bitcast<f32>((127u-u32(k))<<23u);
  var t=fma(2.48015873015873e-5f,r,1.984126984126984e-4f);
  t=fma(t,r,1.3888888888888889e-3f);
  t=fma(t,r,8.333333333333333e-3f);
  t=fma(t,r,4.1666666666666664e-2f);
  t=fma(t,r,1.6666666666666666e-1f);
  t=fma(t,r,0.5f);
  let u=a*fma(t,r*r,r);
  let top=1.0f-a;
  let bot=1.0f+a;
  let inv=1.0f/(bot+u);
  let q=(top-u)*inv;
  let residual=fma(-q,bot,top)-fma(q,u,u);
  let y=fma(residual,inv,q);
  return select(y,-y,z<0.0);
}

@compute @workgroup_size(WG)
fn main(@builtin(workgroup_id) wid:vec3u,@builtin(local_invocation_id) lid:vec3u) {
  let S=p.S;
  let t0=wid.x*S;
  if(t0>=p.B){return;}
  let lane=lid.x;
  let C=p.C;
  let Z=p.Z;
  let w0=wid.y*st[1];
  let in0=wid.y*C*(p.in_mask+1u);
  let out0=wid.y*C*(p.out_mask+1u);
  let h0=wid.y*C*p.B;
  for(var i=lane;i<S*Z;i=i+WG){
    let s=i/Z;
    let oc=i-s*Z;
    let t=t0+s;
    if(t<p.B){
      let n=st[0]+t;
      var acc=0.0;
      for(var k=0u;k<3u;k=k+1u){
        var tap=0.0;
        let back=p.dil*(2u-k);
        let base=in0+((n-back)&p.in_mask)*C;
        let wbase=w0+p.conv_w+oc*C*3u+k;
        for(var ic=0u;ic<C;ic=ic+1u){
          tap=tap+wts[wbase+ic*3u]*ina[base+ic];
        }
        acc=acc+tap;
      }
      // NAM Conv1d adds bias after the three tap reductions. This ordering is
      // confined to NAM. Generic and grouped shaders remain independent.
      acc=acc+wts[w0+p.conv_b+oc];
      acc=acc+wts[w0+p.mix_w+oc]*cond[t];
      zbuf[i]=acc;
    }
  }
  workgroupBarrier();
  for(var i=lane;i<S*C;i=i+WG){
    let s=i/C;
    let c=i-s*C;
    if(t0+s<p.B){abuf[i]=native_tanh(zbuf[s*Z+c]);}
  }
  workgroupBarrier();
  for(var i=lane;i<S*C;i=i+WG){
    let s=i/C;
    let oc=i-s*C;
    let t=t0+s;
    if(t<p.B){
      if(p.head_init==1u){headacc[h0+t*C+oc]=abuf[i];}
      else{headacc[h0+t*C+oc]=headacc[h0+t*C+oc]+abuf[i];}
      let n=st[0]+t;
      var r=0.0;
      for(var ic=0u;ic<C;ic=ic+1u){r=r+wts[w0+p.l1_w+oc*C+ic]*abuf[s*C+ic];}
      r=r+wts[w0+p.l1_b+oc];
      outa[out0+(n&p.out_mask)*C+oc]=ina[in0+(n&p.in_mask)*C+oc]+r;
    }
  }
}
)wgsl";

// Both array heads use the same bindings. Only the final A1 head has a
// bias, which NAM applies to the completed projection before output scaling.
inline constexpr const char* kA1WavenetHeadWgsl = R"wgsl(
struct P { C:u32,H:u32,B:u32,hr_w:u32,hr_b:u32,bias:u32,p0:u32,p1:u32 };
@group(0) @binding(0) var<storage,read> wts:array<f32>;
@group(0) @binding(1) var<storage,read> acc:array<f32>;
@group(0) @binding(2) var<storage,read_write> outp:array<f32>;
@group(0) @binding(3) var<uniform> p:P;
@compute @workgroup_size(64)
fn main(@builtin(global_invocation_id) id:vec3u) {
  let t=id.x;
  if(t>=p.B){return;}
  for(var oc=0u;oc<p.H;oc++){
    var v=0.0;
    for(var ic=0u;ic<p.C;ic++){
      v+=wts[p.hr_w+oc*p.C+ic]*acc[t*p.C+ic];
    }
    if(p.bias==1u){v+=wts[p.hr_b+oc];}
    outp[t*p.H+oc]=v;
  }
}
)wgsl";

} // namespace pulp::gpu_audio::detail
