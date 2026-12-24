// CHOC's (string_view) JSON entry points as the configure-time patches leave
// them: they read only the bytes of the view, which need not be followed by a
// null terminator.

#include <catch2/catch_test_macros.hpp>
#include <choc/text/choc_JSON.h>

#include <cstring>
#include <memory>
#include <string>
#include <string_view>

namespace {

// A heap block of exactly the document's size, so that AddressSanitizer reports
// any read past it.
struct ExactBuffer {
    explicit ExactBuffer(std::string_view text)
        : bytes(new char[text.size()]), size(text.size()) {
        std::memcpy(bytes.get(), text.data(), text.size());
    }
    std::string_view view() const { return {bytes.get(), size}; }

    std::unique_ptr<char[]> bytes;
    std::size_t size;
};

} // namespace

TEST_CASE("CHOC JSON parse rejects truncated documents in an exactly sized buffer",
          "[runtime][choc][json]") {
    for (const std::string_view text :
         {"[", "[1", "[1,", "[1,2 ", "[ \n\t", "{", "{\"a\"", "{\"a\":", "{\"a\":1",
          "{\"a\":\"b", "[\"abc", "[\"abc\\", "[\"\\u12", "[tru", "[nul", "[-", "[1.5e",
          "[\"\xc3"}) {
        INFO("document: " << text);
        const ExactBuffer buffer(text);
        CHECK_THROWS_AS(choc::json::parse(buffer.view()), choc::json::ParseError);
    }
}

TEST_CASE("CHOC JSON parse accepts complete documents in an exactly sized buffer",
          "[runtime][choc][json]") {
    CHECK(choc::json::parse(ExactBuffer("[1]  \n").view()).size() == 1);
    CHECK(choc::json::parse(ExactBuffer("{\"a\":2}").view())["a"].getWithDefault(0) == 2);
    CHECK(choc::json::parse(ExactBuffer("  \n ").view()).isVoid());
    CHECK(choc::json::parse(std::string_view()).isVoid());
    CHECK(choc::json::parseValue(ExactBuffer("12").view()).getWithDefault(0) == 12);
    CHECK(choc::json::parseValue(ExactBuffer("-2.5").view()).getWithDefault(0.0) == -2.5);
    CHECK(choc::json::parseValue(ExactBuffer("true").view()).getWithDefault(false));
    CHECK(choc::json::parseValue(ExactBuffer("\"ab\"").view()).getString() == "ab");
}

// These fail without the patch in an ordinary build too: the bytes after each
// view would complete the document.
TEST_CASE("CHOC JSON parse does not consume bytes past the view", "[runtime][choc][json]") {
    const auto prefix = [](const char* text, std::size_t length) {
        return std::string_view(text, length);
    };
    CHECK_THROWS_AS(choc::json::parse(prefix("[1]", 2)), choc::json::ParseError);
    CHECK_THROWS_AS(choc::json::parse(prefix("{\"a\":1}", 6)), choc::json::ParseError);
    CHECK_THROWS_AS(choc::json::parseValue(prefix("\"ab\"", 3)), choc::json::ParseError);
    CHECK_THROWS_AS(choc::json::parseValue(prefix("true", 3)), choc::json::ParseError);
    CHECK(choc::json::parse(prefix("   [1]", 3)).isVoid());
    CHECK(choc::json::parseValue(prefix("12", 1)).getWithDefault(0) == 1);
    CHECK(choc::json::parse(prefix("[1]]", 3)).size() == 1);
}
