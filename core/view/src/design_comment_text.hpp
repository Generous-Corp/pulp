#pragma once

// Document text written into a generated `//` comment.

#include <string>
#include <string_view>

namespace pulp::view {

// Returns `text` with every line terminator replaced by a space, so an imported
// name, anchor id, label or path cannot end the comment it is written into.
// Covers LF, CR and U+2028 / U+2029 as UTF-8 (JavaScript treats the last two as
// line terminators too). Everything else passes through unchanged:
// lock-to-source matches `// @pulp-anchor <id>` comments by their exact text.
// For line comments only; it does not make text safe inside `/* */`.
inline std::string comment_line_text(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const std::string_view rest = text.substr(i, 3);
        if (rest == "\xE2\x80\xA8" || rest == "\xE2\x80\xA9") {
            out += ' ';
            i += 2;
        } else if (text[i] == '\n' || text[i] == '\r') {
            out += ' ';
        } else {
            out += text[i];
        }
    }
    return out;
}

// comment_line_text() for a comment in generated C++. There a backslash at the
// end of a line joins the next line to the comment, and GCC and Clang do so even
// with whitespace after it, so a final backslash is written as `\x5C`. The same
// goes for the `/` of a final `?\?/`, the trigraph spelling of a backslash.
inline std::string cpp_comment_line_text(std::string_view text) {
    std::string out = comment_line_text(text);
    const auto last = out.find_last_not_of(" \t\v\f");
    if (last == std::string::npos)
        return out;
    if (out[last] == '\\')
        out.replace(last, 1, "\\x5C");
    else if (last >= 2 && out.compare(last - 2, 3, "?\?/") == 0)
        out.replace(last, 1, "\\x2F");
    return out;
}

}  // namespace pulp::view
