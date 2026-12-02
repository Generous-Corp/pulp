#include "cli_common.hpp"

#include <pulp_tooling/gpu_health/health_provider.hpp>

// PULP_CLI_GPU_HEALTH_PROBES is 0 in a tree without the renderer health
// oracles (the in-tree Vellum UI mode), which render through Pulp's 2D
// renderer; that mode runs the compute probe and hands rendering health to
// `vellum diagnose-gpu`. PULP_CLI_GPU_HEALTH_COMPUTE is 0 when the GPU is off.
#ifndef PULP_CLI_GPU_HEALTH_PROBES
#define PULP_CLI_GPU_HEALTH_PROBES 1
#endif
#ifndef PULP_CLI_GPU_HEALTH_COMPUTE
#define PULP_CLI_GPU_HEALTH_COMPUTE 1
#endif

#include <iostream>
#include <string>
#include <vector>

int cmd_doctor_gpu(const std::vector<std::string>& args) {
    bool json = false;
    bool no_render = false;
    for (const auto& arg : args) {
        if (arg == "--json") json = true;
        else if (arg == "--no-render") no_render = true;
        else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: pulp doctor gpu [--no-render] [--json]\n\n"
                         "Runs bounded GPU health probes. In the Vellum UI mode, "
                         "Pulp runs GpuCompute and forwards rendering health to "
                         "`vellum diagnose-gpu`.\n"
                         "  --no-render  Report inventory as unverified without "
                         "acquiring a GPU device\n"
                         "  --json       Emit pulp.gpu-health-result.v2 JSON\n";
            return 0;
        } else {
            std::cerr << "pulp doctor gpu: unknown option '" << arg << "'\n"
                      << "Usage: pulp doctor gpu [--no-render] [--json]\n";
            return 2;
        }
    }

#if !PULP_CLI_GPU_HEALTH_PROBES && !PULP_CLI_GPU_HEALTH_COMPUTE
    (void)json;
    (void)no_render;
    std::cerr << "pulp doctor gpu: unavailable in this SDK, which was built without the GPU\n";
    return 2;
#elif !PULP_CLI_GPU_HEALTH_PROBES
    // An SDK whose UI comes from Vellum: Pulp's own check is the compute probe,
    // and rendering health is `vellum diagnose-gpu`'s.
    auto result = pulp::tooling::gpu_health::run_compute_health_check(!no_render);
    std::string validation_error;
    if (!pulp::tooling::gpu_health::validate(result, &validation_error)) {
        std::cerr << "pulp doctor gpu: internal result validation failed: " << validation_error
                  << "\n";
        return 1;
    }
    if (json)
        std::cout << pulp::tooling::gpu_health::to_json(result, true) << '\n';
    else
        std::cout << pulp::tooling::gpu_health::render_human(result);
    if (no_render)
        return pulp::tooling::gpu_health::exit_code(result);
    // The result's own verdict is at best unavailable (Pulp checks no
    // rendering here), so the compute probe's verdict is Pulp's half.
    const auto compute_verdict = pulp::tooling::gpu_health::compute_probe_verdict(result);

    std::cerr << "\nRendering health (vellum diagnose-gpu):\n";
    std::cerr.flush();
    std::cout.flush();
    // Vellum's report goes to standard error under --json, so standard output
    // stays one JSON document.
    const int rendering = forward_to_vellum("doctor gpu", "diagnose-gpu", {}, json);
    // Exit 4 says only that the rendering capability was unavailable. The
    // selected Vellum may be older than the probe (PULP_VELLUM_CLI or PATH), so
    // the reason is Vellum's own report above, not something Pulp asserts.
    if (rendering == 4) {
        std::cerr << "pulp doctor gpu: the rendering check is unavailable: vellum "
                     "diagnose-gpu reported its GPU rendering capability unavailable "
                     "(its report above gives the reason)\n";
    }
    // vellum diagnose-gpu: 0 pass, 4 capability unavailable, 5 probe failed or
    // invalid. 2 here means no Vellum CLI was found.
    return pulp::tooling::gpu_health::vellum_mode_doctor_exit(compute_verdict, rendering);
#else
    auto provider = pulp::tooling::gpu_health::make_default_health_provider();
    auto result = pulp::tooling::gpu_health::run_health_check(*provider, !no_render);
    std::string validation_error;
    if (!pulp::tooling::gpu_health::validate(result, &validation_error)) {
        std::cerr << "pulp doctor gpu: internal result validation failed: "
                  << validation_error << "\n";
        return 1;
    }

    if (json)
        std::cout << pulp::tooling::gpu_health::to_json(result, true) << '\n';
    else
        std::cout << pulp::tooling::gpu_health::render_human(result);
    return pulp::tooling::gpu_health::exit_code(result);
#endif
}
