// load <plug-in> <case>: runs one case inside the plug-in.
#include <windows.h>

#include <cstdio>
#include <cstdlib>

int main(int argc, char** argv) {
    if (argc != 3)
        return 2;
    const HMODULE module = LoadLibraryA(argv[1]);
    if (!module) {
        std::printf("cannot load %s: %lu\n", argv[1], GetLastError());
        return 100;
    }
    const auto check = reinterpret_cast<int (*)(int)>(GetProcAddress(module, "check_exception"));
    return check ? check(std::atoi(argv[2])) : 101;
}
