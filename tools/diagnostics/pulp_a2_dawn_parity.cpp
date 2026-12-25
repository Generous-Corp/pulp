#include "dawn/dawn_proc.h"
#include "dawn/dawn_version.h"
#include "dawn/native/DawnNative.h"
#include "detail/a2_cpu_reference.hpp"
#include "detail/a2_wgsl.hpp"
#include "webgpu/webgpu_cpp.h"
#include <array>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>
using namespace pulp::gpu_audio::detail;
void require(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(message);
}
void run(wgpu::Instance instance, wgpu::Device device, A2Kind kind, const char* path) {
    const auto c = a2_channels(kind);
    std::array<std::uint32_t, kA2LayerCount> kernels{}, offsets{};
    constexpr std::array<std::uint32_t, kA2LayerCount> ds{
        1, 3, 7, 17, 41, 101, 239, 1, 3, 7, 17, 41, 101, 239, 1, 13, 1, 3, 7, 17, 41, 101, 239};
    unsigned off = c;
    for (size_t l = 0; l < kernels.size(); ++l) {
        kernels[l] = (l == 14 || l == 15) ? 15 : 6;
        offsets[l] = off;
        off += c * c * kernels[l] + c * c + 3 * c;
    }
    std::vector<float> weights(a2_weight_count(kind));
    std::ifstream in(path, std::ios::binary);
    in.read(reinterpret_cast<char*>(weights.data()), weights.size() * sizeof(float));
    require(bool(in) && in.peek() == std::char_traits<char>::eof(), "weights");
    A2ProgramSpec spec{.kind = kind,
                       .sample_rate = 48000,
                       .block_size = 64,
                       .kernels = kernels,
                       .dilations = ds,
                       .weights = weights,
                       .offsets = {.layers = offsets, .head = off, .scale = off + 16 * c + 1}};
    auto plan = make_a2_shader_plan(spec);
    require(bool(plan), "plan");
    A2CpuReference ref(spec);
    require(ref.valid(), "reference");
    auto buffer = [&](uint64_t size, wgpu::BufferUsage usage) {
        wgpu::BufferDescriptor d{};
        d.size = size;
        d.usage = usage;
        return device.CreateBuffer(&d);
    };
    constexpr uint64_t bytes = 64 * sizeof(float);
    const auto param_bytes = plan->params.size() * sizeof(uint32_t);
    const auto weights_bytes = weights.size() * sizeof(float);
    const uint64_t history_bytes = plan->state_samples * sizeof(float);
    auto input = buffer(bytes, wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst);
    auto output = buffer(bytes, wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopySrc);
    auto w = buffer(weights_bytes, wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst);
    auto params = buffer(param_bytes, wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst);
    auto history = buffer(history_bytes, wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst);
    auto readback = buffer(bytes, wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst);
    auto queue = device.GetQueue();
    queue.WriteBuffer(w, 0, weights.data(), weights_bytes);
    std::vector<float> zeros(plan->state_samples);
    queue.WriteBuffer(history, 0, zeros.data(), history_bytes);
    wgpu::ShaderSourceWGSL wgsl{};
    wgsl.code = kA2Wgsl.data();
    wgpu::ShaderModuleDescriptor sh{};
    sh.nextInChain = &wgsl;
    auto module = device.CreateShaderModule(&sh);
    wgpu::ComputePipelineDescriptor p{};
    p.compute.module = module;
    p.compute.entryPoint = "main";
    auto pipeline = device.CreateComputePipeline(&p);
    require(bool(pipeline), "pipeline");
    std::array<wgpu::BindGroupEntry, 5> entries{};
    std::array<wgpu::Buffer, 5> buffers{input, output, w, params, history};
    std::array<uint64_t, 5> sizes{bytes, bytes, weights_bytes, param_bytes, history_bytes};
    for (uint32_t i = 0; i < 5; ++i) {
        entries[i].binding = i;
        entries[i].buffer = buffers[i];
        entries[i].size = sizes[i];
    }
    wgpu::BindGroupDescriptor bd{};
    bd.layout = pipeline.GetBindGroupLayout(0);
    bd.entryCount = 5;
    bd.entries = entries.data();
    auto bind = device.CreateBindGroup(&bd);
    require(bool(bind), "bind group");
    std::array<float, 64> signal{}, expected{};
    double peak = 0;
    for (unsigned block = 0; block < 160; ++block) {
        for (unsigned j = 0; j < 64; ++j)
            signal[j] = (block < 100 ? 0.12f * std::sin(float(block * 64 + j) * 0.071f) : 0.0f);
        require(ref.process(signal, expected), "CPU reference");
        plan->params[2] = block * 64;
        queue.WriteBuffer(params, 0, plan->params.data(), param_bytes);
        queue.WriteBuffer(input, 0, signal.data(), bytes);
        auto encoder = device.CreateCommandEncoder();
        auto pass = encoder.BeginComputePass();
        pass.SetPipeline(pipeline);
        pass.SetBindGroup(0, bind);
        pass.DispatchWorkgroups(1);
        pass.End();
        encoder.CopyBufferToBuffer(output, 0, readback, 0, bytes);
        auto command = encoder.Finish();
        queue.Submit(1, &command);
        struct MapState {
            bool done = false, ok = false;
        };
        auto mapping = std::make_shared<MapState>();
        readback.MapAsync(wgpu::MapMode::Read, 0, bytes, wgpu::CallbackMode::AllowProcessEvents,
                          [mapping](wgpu::MapAsyncStatus status, wgpu::StringView) {
                              mapping->ok = status == wgpu::MapAsyncStatus::Success;
                              mapping->done = true;
                          });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!mapping->done && std::chrono::steady_clock::now() < deadline) {
            instance.ProcessEvents();
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
        require(mapping->done && mapping->ok, "readback");
        const auto* actual = static_cast<const float*>(readback.GetConstMappedRange(0, bytes));
        require(actual, "mapped");
        for (unsigned j = 0; j < 64; ++j) {
            require(std::isfinite(actual[j]), "nonfinite");
            peak = std::max(peak, double(std::abs(actual[j] - expected[j])));
        }
        readback.Unmap();
    }
    std::cout << "GPU channels=" << c << " blocks=160 peak=" << peak
              << " residual_dbfs=" << 20 * std::log10(peak) << "\n";
    require(peak <= std::pow(10., -95. / 20.), "parity threshold");
}
int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "Usage: pulp_a2_dawn_parity <lite-f32-weights> <full-f32-weights>\n";
        return 2;
    }
    try {
        const auto& procs = dawn::native::GetProcs();
        require(std::equal(dawn::kDawnVersion.begin(), dawn::kDawnVersion.end(), procs.version),
                "Dawn native revision mismatch");
        dawnProcSetProcs(&procs);
        dawn::native::Instance native;
        wgpu::Instance instance(native.Get());
        wgpu::RequestAdapterOptions options{};
        options.backendType = wgpu::BackendType::Metal;
        auto adapters = native.EnumerateAdapters(&options);
        require(!adapters.empty(), "Metal adapter");
        wgpu::DeviceDescriptor desc{};
        auto device = wgpu::Device::Acquire(adapters[0].CreateDevice(&desc));
        require(bool(device), "device");
        run(instance, device, A2Kind::kLite, argv[1]);
        run(instance, device, A2Kind::kFull, argv[2]);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
