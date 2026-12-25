// The locked Skia and Dawn archives are built with _HAS_EXCEPTIONS=0. MSVC's
// standard library then compiles the same exception classes differently: a
// std::runtime_error keeps the caller's pointer instead of copying the message.
// These inline functions have the same names in every image, and the linker keeps
// the first copy it reads. Code that comes after the archives on the link line
// then throws exceptions whose message is freed before a handler can read it.
//
// This file emits the copies built with exceptions, without inlining, so each
// one exists to be kept. It is linked as an object file, not a library: the
// linker reads objects before any library, whole-archive ones included.
// VellumGpuRuntime::Dawn carries it (cmake/GpuRuntimeDawn.cmake).
//
// Rule: all members of one class must come from the same side. The two layouts
// differ, and a constructor from here with a destructor from an archive crashes.
// A class added below needs every constructor and helper the archives define.
// tests/check_windows_std_exceptions.cmake refuses any member from an archive.
//
// Archive code uses these copies too. It reserves the smaller object of its own
// layout, so a constructor from here writes up to 8 bytes past it. That is safe
// only because archive code that builds an exception itself never goes on: its
// next call is always stdext::exception::_Raise, which ends the process. See
// _Raise below. The throwing helpers are different; see the second limit.
//
// Limit: many of the archives' stream functions (flush, some operator<<) have
// clear() inlined and end the process where they should throw. A stream with
// exceptions() set can still abort if the linker keeps one of those. Only
// archives built with exceptions fix that.
//
// Limit: archive code that calls a throwing helper, such as
// std::_Throw_bad_optional_access, gets the copy from here, which throws. The
// exception then passes through archive frames whose destructors do not run, so
// a lock held there stays locked. Code that catches it must not go on using Skia
// or Dawn. The archives' own copy ended the process. Only archives built with
// exceptions fix that.

#if defined(_HAS_EXCEPTIONS) && !_HAS_EXCEPTIONS
#error "This file must be compiled with exceptions"
#endif

#include <cstddef>
#include <format>
#include <intrin.h>
#include <ios>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <variant>
#include <vector>

// What the archives call instead of throw. Their version first calls a virtual
// function that only their classes have, which would read past the end of our
// vtables. This one ends the process at once, as theirs does after that call.
namespace stdext {
class exception {
public:
    [[noreturn]] __declspec(noinline) void _Raise() const {
        __fastfail(5);  // FAST_FAIL_INVALID_ARG, the code of _invoke_watson
    }
};
} // namespace stdext

namespace gpu_runtime::detail {

void use_std_exceptions(int which, std::ios& stream) {
    const std::string text = "text";
    const auto code = std::make_error_code(std::errc::invalid_argument);
    switch (which) {
    case 0: throw std::runtime_error(text);
    case 1: throw std::runtime_error("text");
    case 2: throw std::system_error(code);
    case 3: throw std::system_error(code, "text");
    case 4: throw std::system_error(code, text);
    case 5: throw std::bad_optional_access();
    case 6: throw std::bad_variant_access();
    case 7: throw std::format_error("text");
    case 8: std::_Throw_bad_optional_access();
    case 9: std::_Throw_bad_variant_access();
    case 10: std::_Throw_bad_array_new_length();
    case 11: std::_Throw_tree_length_error();
    case 12: std::_Throw_format_error("text");
    case 13: std::_Throw_system_error(std::errc::invalid_argument);
    case 14: std::_Throw_system_error_from_std_win_error(static_cast<__std_win_error>(87));
    case 15: throw std::ios_base::failure("text", code);
    case 16: stream.std::ios_base::clear(std::ios_base::badbit); break;
    case 17: stream.std::ios_base::clear(std::ios_base::badbit, true); break;
    case 18: stream.clear(std::ios_base::badbit, true); break;
    case 19: stream.setstate(std::ios_base::badbit, true); break;
    case 20: stdext::exception()._Raise();
    default: break;
    }
}

} // namespace gpu_runtime::detail
