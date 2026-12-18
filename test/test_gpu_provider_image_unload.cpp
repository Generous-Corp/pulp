// Several Pulp plug-ins built against one SDK share one copy of Vellum's
// provider library in a host process, and with it one Dawn bootstrap registry
// and one proc-installer slot. A host can unload a plug-in image before it ever
// creates a device (a scan, a reload). Nothing that image registered may point
// into it afterwards: the next plug-in must still get a device, and must not
// call into the unloaded image's code or read its data. The first image
// announces an instance, so the provider's bootstrap registry records its
// bundle identifier, whose characters live in that image; the registry must
// have copied them.
//
// This executable links the provider library but not Pulp's device layer, so
// it plays a host that keeps the provider loaded while plug-in images come and
// go. A crash here is the failure this test exists to catch.
//
// macOS never unloads an image that holds thread-local variables or
// Objective-C metadata. The stand-in plug-in images carry neither (the device
// layer keeps none of its own), so the first one really leaves the process;
// the test checks that it did before loading the second. Both stand-ins are the
// same code, so the second could be mapped where the first was and run a stale
// pointer by luck; the first image's address range is reserved, inaccessible,
// before the second loads, so any call into it faults.

#include "support/gpu_device_expectation.hpp"

#include <vellum/graphics/dawn_bootstrap.hpp>

#include <catch2/catch_test_macros.hpp>

#include <dlfcn.h>
#include <mach-o/loader.h>
#include <sys/mman.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>

namespace {

using ComputeReady = int (*)();
using AnnounceInstance = void (*)();

const char* image_a = PULP_TEST_PROVIDER_IMAGE_A;
const char* image_b = PULP_TEST_PROVIDER_IMAGE_B;

// The span of address space a loaded image's segments occupy.
std::size_t mapped_span(const void* base) {
    const auto* header = static_cast<const mach_header_64*>(base);
    const auto* command = reinterpret_cast<const load_command*>(header + 1);
    std::uint64_t low = UINT64_MAX;
    std::uint64_t high = 0;
    for (std::uint32_t index = 0; index < header->ncmds; ++index) {
        if (command->cmd == LC_SEGMENT_64) {
            const auto* segment = reinterpret_cast<const segment_command_64*>(command);
            if (segment->vmsize != 0 && segment->initprot != 0) {
                low = std::min(low, segment->vmaddr);
                high = std::max(high, segment->vmaddr + segment->vmsize);
            }
        }
        command = reinterpret_cast<const load_command*>(reinterpret_cast<const char*>(command) +
                                                        command->cmdsize);
    }
    return high > low ? static_cast<std::size_t>(high - low) : 0;
}

} // namespace

TEST_CASE("A Pulp plug-in image unloaded before any device exists leaves nothing behind on "
          "Vellum's provider library",
          "[render][gpu][vellum-provider]") {
    void* first = dlopen(image_a, RTLD_NOW | RTLD_LOCAL);
    INFO((first == nullptr ? dlerror() : ""));
    REQUIRE(first != nullptr);
    const auto announce =
        reinterpret_cast<AnnounceInstance>(dlsym(first, "pulp_test_image_announce_instance"));
    REQUIRE(announce != nullptr);
    announce();
    Dl_info info{};
    REQUIRE(dladdr(dlsym(first, "pulp_test_image_compute_ready"), &info) != 0);
    void* const first_base = info.dli_fbase;
    const std::size_t first_span = mapped_span(first_base);
    REQUIRE(first_span != 0);
    REQUIRE(dlclose(first) == 0);
    // The first image really left the process, so anything that still pointed
    // into it would now point at unmapped memory.
    REQUIRE(dlopen(image_a, RTLD_NOW | RTLD_NOLOAD) == nullptr);
    void* const guard = mmap(first_base, first_span, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    REQUIRE(guard == first_base);

    void* second = dlopen(image_b, RTLD_NOW | RTLD_LOCAL);
    INFO((second == nullptr ? dlerror() : ""));
    REQUIRE(second != nullptr);
    const auto ready =
        reinterpret_cast<ComputeReady>(dlsym(second, "pulp_test_image_compute_ready"));
    REQUIRE(ready != nullptr);
    const int result = ready();

    // The registry still names the first image's bundle, read from its own
    // storage: a registration naming another Dawn revision is refused with it.
    const vellum::graphics::DawnBootstrap other{
        .abi_version = vellum::graphics::kDawnBootstrapAbiVersion,
        .callback = [](const vellum::graphics::DawnBootstrapRequest&, void*,
                       std::string*) { return vellum::graphics::DawnBootstrapResult::failed; },
        .context = nullptr};
    std::string error;
    CHECK_FALSE(vellum::graphics::register_dawn_bootstrap_for_bundle(
        "com.pulp.test.provider-image-other", other, "not-this-process-revision", &error));
    INFO("refusal: " << error);
    CHECK(error.find("bundle com.pulp.test.provider-image-a") != std::string::npos);

    dlclose(second);
    munmap(guard, first_span);
    if (result != 1)
        pulp::test::gpu_unavailable("the second plug-in image's GpuCompute found no device");
}
