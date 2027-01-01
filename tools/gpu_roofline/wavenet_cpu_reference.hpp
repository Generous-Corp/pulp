#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pulp::tools::wavenet {

struct ArrayShape {
    uint32_t input_size, channels, head_size, kernel;
    bool head_bias;
    std::vector<uint32_t> dilations;
};

struct ModelShape {
    std::string name;
    std::vector<ArrayShape> arrays;
    float head_scale = 0.02f;
    std::vector<float> weights; // empty -> synthesized per instance
    std::string provenance;
};

// Independent double-precision streaming reference of the documented WaveNet
// (rechannel -> dilated layers with input mixin, Tanh, residual and head
// accumulate -> head rechannel, chained array to array, then head_scale).
inline std::vector<double> cpu_reference(const ModelShape& m, const std::vector<float>& w,
                                         const std::vector<float>& x) {
    const std::size_t T = x.size();
    std::vector<double> cur(T); // array input, input_size channels, sample-major
    for (std::size_t t = 0; t < T; ++t)
        cur[t] = x[t];
    std::size_t cur_ch = 1;
    std::vector<double> head_in; // previous array's head output (head_size == channels)
    std::size_t off = 0;
    std::vector<double> out(T, 0.0);
    for (std::size_t ai = 0; ai < m.arrays.size(); ++ai) {
        const auto& a = m.arrays[ai];
        const std::size_t C = a.channels, K = a.kernel;
        std::vector<double> act(T * C, 0.0);
        for (std::size_t t = 0; t < T; ++t)
            for (uint32_t oc = 0; oc < C; ++oc) {
                double acc = 0.0;
                for (uint32_t ic = 0; ic < cur_ch; ++ic)
                    acc += w[off + oc * cur_ch + ic] * cur[t * cur_ch + ic];
                act[t * C + oc] = acc;
            }
        off += C * cur_ch;
        std::vector<double> head(T * C, 0.0);
        if (ai > 0)
            head = head_in;
        std::vector<double> next(T * C), z(C), av(C);
        for (uint32_t dil : a.dilations) {
            const std::size_t cw = off, cb = cw + C * C * K, mw = cb + C, lw = mw + C,
                              lb = lw + C * C;
            for (std::size_t t = 0; t < T; ++t) {
                for (uint32_t oc = 0; oc < C; ++oc) {
                    double acc = w[cb + oc];
                    for (uint32_t k = 0; k < K; ++k) {
                        const std::size_t back = static_cast<std::size_t>(dil) * (K - 1u - k);
                        if (t < back)
                            continue; // zero history before the stream
                        for (uint32_t ic = 0; ic < C; ++ic)
                            acc += w[cw + oc * C * K + ic * K + k] * act[(t - back) * C + ic];
                    }
                    acc += static_cast<double>(w[mw + oc]) * x[t];
                    z[oc] = acc;
                }
                for (uint32_t c = 0; c < C; ++c) {
                    av[c] = std::tanh(z[c]);
                    head[t * C + c] += av[c];
                }
                for (uint32_t oc = 0; oc < C; ++oc) {
                    double r = w[lb + oc];
                    for (uint32_t ic = 0; ic < C; ++ic)
                        r += w[lw + oc * C + ic] * av[ic];
                    next[t * C + oc] = act[t * C + oc] + r;
                }
            }
            act.swap(next);
            off = lb + C;
        }
        const std::size_t H = a.head_size;
        std::vector<double> hout(T * H);
        for (std::size_t t = 0; t < T; ++t)
            for (uint32_t oc = 0; oc < H; ++oc) {
                double acc = a.head_bias ? w[off + H * C + oc] : 0.0;
                for (uint32_t ic = 0; ic < C; ++ic)
                    acc += w[off + oc * C + ic] * head[t * C + ic];
                hout[t * H + oc] = acc;
            }
        off += H * C + (a.head_bias ? H : 0u);
        head_in = hout;
        cur = act;
        cur_ch = C;
        if (ai + 1 == m.arrays.size())
            for (std::size_t t = 0; t < T; ++t)
                out[t] = hout[t * H] * w.back();
    }
    return out;
}

} // namespace pulp::tools::wavenet
