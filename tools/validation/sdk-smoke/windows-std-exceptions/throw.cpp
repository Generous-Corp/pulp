#include <cstdint>
#include <ios>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <variant>

// Where the thrown text was, for comparison with where the message is.
std::uintptr_t thrown_text = 0;

void throw_string() {
    const std::string text(80, 'v');
    thrown_text = reinterpret_cast<std::uintptr_t>(text.c_str());
    throw std::runtime_error(text);
}

void throw_c_string() {
    const std::string text(80, 'v');
    thrown_text = reinterpret_cast<std::uintptr_t>(text.c_str());
    throw std::runtime_error(text.c_str());
}

void throw_system_error() {
    throw std::system_error(std::make_error_code(std::errc::io_error), "text");
}

void read_empty_optional() {
    volatile bool set = false;
    std::optional<int> value;
    if (set)
        value = 1;
    (void)value.value();
}

void read_other_alternative() {
    std::variant<int, std::string> value = 1;
    (void)std::get<std::string>(value);
}

void fail_stream() {
    std::ostringstream stream;
    stream.exceptions(std::ios_base::badbit);
    stream.setstate(std::ios_base::badbit);
}
