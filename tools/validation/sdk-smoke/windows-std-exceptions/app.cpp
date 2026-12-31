#include <pulp/render/gpu_surface.hpp>

#include <cstdlib>

extern "C" int check_exception(int which);

int main(int argc, char** argv) {
    // Never taken: the call only has to pull in the renderer and its archives.
    if (argc > 2)
        return pulp::render::GpuSurface::create_dawn() ? 1 : 2;
    return argc == 2 ? check_exception(std::atoi(argv[1])) : 2;
}
