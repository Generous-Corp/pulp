#include <iostream>
#include <pulp/device/package.hpp>
int main(int argc, char** argv) {
    if (argc != 2)
        return 2;
    auto package = pulp::device::load_package(argv[1]);
    if (!package) {
        std::cerr << pulp::device::to_string(package.error().code) << '\n';
        return 1;
    }
    std::cout << package.value().id << ' ' << package.value().parameters.size() << '\n';
    return 0;
}
