#include <cstdint>
#include <cstdio>
#include <exception>
#include <iterator>

extern std::uintptr_t thrown_text;
void throw_string();
void throw_c_string();
void throw_system_error();
void read_empty_optional();
void read_other_alternative();
void fail_stream();

// Runs one case, because a failing one can end the process. Returns 0 when the
// exception arrives intact and 99 past the last case.
extern "C" __declspec(dllexport) int check_exception(int which) {
    static constexpr struct {
        const char* name;
        void (*thrower)();
        bool has_text;
    } cases[] = {
        {"runtime_error(std::string)", throw_string, true},
        {"runtime_error(const char*)", throw_c_string, true},
        {"system_error", throw_system_error, false},
        {"bad_optional_access", read_empty_optional, false},
        {"bad_variant_access", read_other_alternative, false},
        {"failed stream", fail_stream, false},
    };
    if (which < 0 || which >= static_cast<int>(std::size(cases)))
        return 99;
    const auto& test = cases[which];
    std::printf("%s: ", test.name);
    std::fflush(stdout);
    try {
        test.thrower();
    } catch (const std::exception& error) {
        // Compares addresses only: the text itself may already be freed.
        const bool lost =
            test.has_text && reinterpret_cast<std::uintptr_t>(error.what()) == thrown_text;
        std::puts(lost ? "points at the caller's text" : "caught");
        return lost ? 3 : 0;
    }
    std::puts("nothing was thrown");
    return 4;
}
