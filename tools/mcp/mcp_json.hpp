// mcp_json.hpp — JSON-RPC 2.0 framing + minimal JSON field extraction
// for the pulp-mcp server.
//
// The pulp-mcp server deliberately avoids an external JSON dependency;
// these are the minimal building blocks for emitting JSON-RPC envelopes
// and pulling scalar fields out of an incoming request.
//
// Helpers are header-inline so the framing layer can be shared by the
// protocol handler and per-domain tool modules without an extra TU or
// ODR concern.

#pragma once

#include <cctype>
#include <cstddef>
#include <limits>
#include <string>

namespace pulp_mcp {

// ── JSON emit ────────────────────────────────────────────────────────────────

// Escape + quote a string as a JSON string literal.
inline std::string json_string(const std::string& s) {
    std::string out = "\"";
    constexpr char hex[] = "0123456789abcdef";
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    const auto byte = static_cast<unsigned char>(c);
                    out += "\\u00";
                    out += hex[(byte >> 4) & 0x0f];
                    out += hex[byte & 0x0f];
                } else {
                    out += c;
                }
                break;
        }
    }
    out += "\"";
    return out;
}

inline std::size_t json_string_encoded_size(const std::string& s) noexcept {
    std::size_t size = 2;
    for (const auto c : s) {
        const auto byte = static_cast<unsigned char>(c);
        const std::size_t added =
            c == '\n' || c == '\r' || c == '\t' || c == '"' || c == '\\'
                ? 2
                : (byte < 0x20 ? 6 : 1);
        if (size > std::numeric_limits<std::size_t>::max() - added)
            return std::numeric_limits<std::size_t>::max();
        size += added;
    }
    return size;
}

// JSON-RPC 2.0 error envelope.
inline std::string json_error(const std::string& id, int code, const std::string& msg) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + id +
           ",\"error\":{\"code\":" + std::to_string(code) +
           ",\"message\":" + json_string(msg) + "}}";
}

// JSON-RPC 2.0 result envelope.
inline std::string json_result(const std::string& id, const std::string& result_json) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":" + result_json + "}";
}

// MCP tool-call result payload: a text content block plus the raw
// structured JSON under structuredContent.
inline std::string json_tool_payload(const std::string& structured_json, bool is_error = false) {
    return "{\"content\":[{\"type\":\"text\",\"text\":" + json_string(structured_json) + "}]," +
           (is_error ? "\"isError\":true," : "") + "\"structuredContent\":" + structured_json + "}";
}

inline std::size_t json_tool_payload_size(const std::string& structured_json) noexcept {
    constexpr std::size_t framing = sizeof("{\"content\":[{\"type\":\"text\",\"text\":") - 1 +
                                    sizeof("}],\"structuredContent\":") - 1 +
                                    sizeof("}") - 1;
    const auto quoted = json_string_encoded_size(structured_json);
    if (quoted > std::numeric_limits<std::size_t>::max() - framing ||
        structured_json.size() >
            std::numeric_limits<std::size_t>::max() - framing - quoted)
        return std::numeric_limits<std::size_t>::max();
    return framing + quoted + structured_json.size();
}

// ── JSON field extraction (simple, dependency-free parsing) ──────────────────

// Pull a string value for `key` out of a flat JSON object. Returns empty
// on any miss. Honors backslash-escaped quotes inside the value.
inline std::string extract_string(const std::string& json, const std::string& key) {
    auto key_pos = json.find("\"" + key + "\"");
    if (key_pos == std::string::npos) return {};

    auto colon = json.find(':', key_pos + key.size() + 2);
    if (colon == std::string::npos) return {};

    auto start = colon + 1;
    while (start < json.size() && std::isspace(static_cast<unsigned char>(json[start]))) ++start;
    if (start >= json.size() || json[start] != '"') return {};

    auto end = json.find('"', start + 1);
    while (end != std::string::npos && json[end - 1] == '\\') {
        end = json.find('"', end + 1);
    }
    if (end == std::string::npos) return {};

    return json.substr(start + 1, end - start - 1);
}

// Decode the JSON string literal whose opening quote is at `start` into
// `out`, resolving every escape (including \uXXXX and surrogate pairs) to
// UTF-8. Returns false for an unterminated literal, a raw control character,
// an unknown escape, a malformed or unpaired \u escape, or an escaped NUL,
// which no file path or argv entry can carry.
inline bool decode_json_string_at(const std::string& json, std::size_t start, std::string& out) {
    if (start >= json.size() || json[start] != '"')
        return false;
    const auto hex4 = [&](std::size_t at, unsigned& value) {
        if (at + 4 > json.size())
            return false;
        value = 0;
        for (std::size_t i = at; i < at + 4; ++i) {
            const auto c = static_cast<unsigned char>(json[i]);
            if (!std::isxdigit(c))
                return false;
            value = value * 16 +
                    static_cast<unsigned>(std::isdigit(c) ? c - '0' : std::tolower(c) - 'a' + 10);
        }
        return true;
    };
    std::string decoded;
    for (std::size_t i = start + 1; i < json.size(); ++i) {
        const auto c = static_cast<unsigned char>(json[i]);
        if (c == '"') {
            out = std::move(decoded);
            return true;
        }
        if (c < 0x20)
            return false;
        if (c != '\\') {
            decoded += static_cast<char>(c);
            continue;
        }
        if (++i >= json.size())
            return false;
        switch (json[i]) {
        case '"':
            decoded += '"';
            break;
        case '\\':
            decoded += '\\';
            break;
        case '/':
            decoded += '/';
            break;
        case 'b':
            decoded += '\b';
            break;
        case 'f':
            decoded += '\f';
            break;
        case 'n':
            decoded += '\n';
            break;
        case 'r':
            decoded += '\r';
            break;
        case 't':
            decoded += '\t';
            break;
        case 'u': {
            unsigned cp = 0;
            if (!hex4(i + 1, cp))
                return false;
            i += 4;
            if (cp >= 0xDC00 && cp <= 0xDFFF)
                return false;
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                unsigned low = 0;
                if (i + 2 >= json.size() || json[i + 1] != '\\' || json[i + 2] != 'u' ||
                    !hex4(i + 3, low) || low < 0xDC00 || low > 0xDFFF)
                    return false;
                i += 6;
                cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
            }
            if (cp == 0)
                return false;
            if (cp < 0x80) {
                decoded += static_cast<char>(cp);
            } else if (cp < 0x800) {
                decoded += static_cast<char>(0xC0 | (cp >> 6));
                decoded += static_cast<char>(0x80 | (cp & 0x3F));
            } else if (cp < 0x10000) {
                decoded += static_cast<char>(0xE0 | (cp >> 12));
                decoded += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                decoded += static_cast<char>(0x80 | (cp & 0x3F));
            } else {
                decoded += static_cast<char>(0xF0 | (cp >> 18));
                decoded += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
                decoded += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                decoded += static_cast<char>(0x80 | (cp & 0x3F));
            }
            break;
        }
        default:
            return false;
        }
    }
    return false;
}

// The decoded string value for `key` in a flat JSON object. Unlike
// extract_string, escapes are resolved, so the result is the caller's actual
// text (a Windows path keeps single backslashes). Returns false when `key` is
// absent, is not a string, or its literal is malformed.
inline bool extract_decoded_string(const std::string& json, const std::string& key,
                                   std::string& out) {
    auto key_pos = json.find("\"" + key + "\"");
    if (key_pos == std::string::npos)
        return false;
    auto colon = json.find(':', key_pos + key.size() + 2);
    if (colon == std::string::npos)
        return false;
    auto start = colon + 1;
    while (start < json.size() && std::isspace(static_cast<unsigned char>(json[start])))
        ++start;
    return decode_json_string_at(json, start, out);
}

// Pull the raw token (string-with-quotes, number, or null) for `key`.
inline std::string extract_raw(const std::string& json, const std::string& key) {
    auto key_pos = json.find("\"" + key + "\"");
    if (key_pos == std::string::npos) return {};

    auto colon = json.find(':', key_pos + key.size() + 2);
    if (colon == std::string::npos) return {};

    // Skip whitespace
    auto start = colon + 1;
    while (start < json.size() && (json[start] == ' ' || json[start] == '\t')) ++start;

    if (start >= json.size()) return {};

    // If it's a string
    if (json[start] == '"') {
        auto end = json.find('"', start + 1);
        while (end != std::string::npos && json[end - 1] == '\\')
            end = json.find('"', end + 1);
        if (end == std::string::npos) return {};
        return json.substr(start, end - start + 1);
    }

    // If it's a number or null
    auto end = json.find_first_of(",}", start);
    if (end == std::string::npos) end = json.size();
    auto value = json.substr(start, end - start);
    // Trim
    while (!value.empty() && (value.back() == ' ' || value.back() == '\n')) value.pop_back();
    return value;
}

// Typed extractors — fall back to `fallback` on miss / parse failure.
inline int extract_int(const std::string& json, const std::string& key, int fallback) {
    auto raw = extract_raw(json, key);
    if (raw.empty() || raw == "null") return fallback;
    try {
        std::size_t pos = 0;
        int value = std::stoi(raw, &pos);
        while (pos < raw.size()) {
            if (!std::isspace(static_cast<unsigned char>(raw[pos]))) return fallback;
            ++pos;
        }
        return value;
    } catch (...) {
        return fallback;
    }
}

inline double extract_double(const std::string& json, const std::string& key, double fallback) {
    auto raw = extract_raw(json, key);
    if (raw.empty() || raw == "null") return fallback;
    try {
        std::size_t pos = 0;
        double value = std::stod(raw, &pos);
        while (pos < raw.size()) {
            if (!std::isspace(static_cast<unsigned char>(raw[pos]))) return fallback;
            ++pos;
        }
        return value;
    } catch (...) {
        return fallback;
    }
}

inline bool extract_bool(const std::string& json, const std::string& key, bool fallback) {
    auto raw = extract_raw(json, key);
    if (raw.empty() || raw == "null") return fallback;
    return raw == "true" ? true : raw == "false" ? false : fallback;
}

}  // namespace pulp_mcp
