// The Dawn revision this library is compiled for, as text that can be read from
// the built library. release_artifact_contents.py requires it in a packed SDK.
#include "dawn/dawn_version.h"

#include <array>
#include <cstddef>
#include <string_view>

namespace {

constexpr std::string_view kLabel = "pulp dawn revision: ";
constexpr std::size_t kDigits = 2 * dawn::kDawnVersion.size();

consteval std::array<char, kLabel.size() + kDigits + 2> revision_text() {
    std::array<char, kLabel.size() + kDigits + 2> text{};
    std::size_t at = 0;
    for (const char c : kLabel)
        text[at++] = c;
    for (const auto byte : dawn::kDawnVersion) {
        text[at++] = "0123456789abcdef"[byte >> 4];
        text[at++] = "0123456789abcdef"[byte & 15];
    }
    text[at] = ';'; // the last element stays zero
    return text;
}

} // namespace

// External linkage keeps it in the library although no code uses it.
extern const std::array<char, kLabel.size() + kDigits + 2> pulp_dawn_revision_text;
const std::array<char, kLabel.size() + kDigits + 2> pulp_dawn_revision_text = revision_text();
