#pragma once

/// @file json_text.hpp
/// JSON text for anything that is kept: a song, a preset, a settings file.
///
/// choc::json::toString() and getEscapedQuotedString() write through a
/// std::ostringstream. When memory runs out, the stream catches the error, and
/// they return text with a piece missing as if nothing had happened. These write
/// the same text and throw std::bad_alloc instead; only, where the program has a
/// global C++ locale that groups digits, CHOC writes 1,000 and these write 1000,
/// which is JSON. A caller that runs on a host's thread must catch std::bad_alloc
/// and keep what it saved before. Without
/// exceptions (the web builds) running out of memory ends the program inside
/// operator new, as it always did there.
///
/// Header-only, so that it uses the CHOC its includer was built with.

#include <choc/text/choc_JSON.h>

#include <cstdint>
#include <locale>
#include <new>
#include <sstream>
#include <string>
#include <string_view>

namespace pulp::runtime {

/// A std::ostringstream whose str() throws std::bad_alloc when any text was
/// lost on the way. Its numbers are JSON whatever the global C++ locale. Give it
/// json_quoted(), never choc::json::getEscapedQuotedString(), which has a stream
/// of its own.
class CheckedTextStream : public std::ostringstream {
  public:
    CheckedTextStream() {
        imbue(std::locale::classic());
    }
    std::string str() const {
        if (!good()) // writing to memory fails only for want of memory
            throw std::bad_alloc();
        return std::ostringstream::str();
    }
};

namespace detail {
/// Just what CHOC's JSON functions need of a stream.
struct TextAppender {
    std::string& text;
    TextAppender& operator<<(char c) {
        text.push_back(c);
        return *this;
    }
    TextAppender& operator<<(const char* s) {
        text.append(s);
        return *this;
    }
};

inline void append_json_quoted(std::string& out, std::string_view s) {
    const std::string terminated(s); // like CHOC, ends at an embedded NUL
    TextAppender appender{out};
    out.push_back('"');
    choc::json::writeWithEscapeCharacters(appender, choc::text::UTF8Pointer(terminated.c_str()));
    out.push_back('"');
}

/// choc::json::Writer, except that it appends. @p indent is where the current
/// line starts; negative means one line.
inline void append_json(std::string& out, const choc::value::ValueView& v, int indent) {
    const auto new_line = [&](int columns) {
        out.push_back('\n');
        out.append(static_cast<std::size_t>(columns), ' ');
    };
    const auto list = [&](char open, char close, std::uint32_t size, auto&& item) {
        const bool lines = indent >= 0 && size != 0;
        const int inner = lines ? indent + 2 : indent;
        out.push_back(open);
        for (std::uint32_t i = 0; i < size; ++i) {
            if (lines) {
                if (i != 0)
                    out.push_back(',');
                new_line(inner);
            } else if (i != 0) {
                out.append(", ");
            }
            item(i, inner);
        }
        if (lines)
            new_line(indent);
        out.push_back(close);
    };

    if (v.isVoid())
        out.append("null");
    else if (v.isString())
        append_json_quoted(out, v.getString());
    else if (v.isBool())
        out.append(v.getBool() ? "true" : "false");
    else if (v.isFloat())
        out.append(choc::json::doubleToString(v.get<double>()));
    else if (v.isInt())
        out.append(std::to_string(v.get<std::int64_t>()));
    else if (v.isObject())
        list('{', '}', v.size(), [&](std::uint32_t i, int inner) {
            const auto member = v.getObjectMemberAt(i);
            append_json_quoted(out, member.name);
            out.append(": ");
            append_json(out, member.value, inner);
        });
    else if (v.isArray() || v.isVector())
        list('[', ']', v.size(),
             [&](std::uint32_t i, int inner) { append_json(out, v[i], inner); });
}
} // namespace detail

/// @p s in quotes and escaped: choc::json::getEscapedQuotedString().
inline std::string json_quoted(std::string_view s) {
    std::string out;
    detail::append_json_quoted(out, s);
    return out;
}

/// choc::json::toString(@p value, @p use_line_breaks).
inline std::string json_text(const choc::value::ValueView& value, bool use_line_breaks = false) {
    std::string out;
    detail::append_json(out, value, use_line_breaks ? 0 : -1);
    return out;
}

} // namespace pulp::runtime
