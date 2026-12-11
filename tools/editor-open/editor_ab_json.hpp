#pragma once

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace pulp::tools::editor_ab {

// The observations are JSON: every string goes through quote(), so a bundle path, plug-in name
// or step label holding a quote, backslash or control character stays one intact JSON string.
// Non-finite numbers are written as null.
class Json {
  public:
    std::string out;
    Json& obj(const char* k = nullptr) {
        item(k);
        out += '{';
        first_.push_back(true);
        return *this;
    }
    Json& arr(const char* k = nullptr) {
        item(k);
        out += '[';
        first_.push_back(true);
        return *this;
    }
    Json& end_obj() {
        out += '}';
        first_.pop_back();
        return *this;
    }
    Json& end_arr() {
        out += ']';
        first_.pop_back();
        return *this;
    }
    Json& str(const char* k, const std::string& v) {
        item(k);
        quote(v);
        return *this;
    }
    Json& num(const char* k, double v, int prec = 4) {
        item(k);
        if (!std::isfinite(v)) {
            out += "null";
            return *this;
        }
        char b[64];
        snprintf(b, sizeof b, "%.*f", prec, v);
        out += b;
        return *this;
    }
    Json& real(const char* k, double v) {
        item(k);
        char b[32];
        snprintf(b, sizeof b, "%.17g", v);
        out += std::isfinite(v) ? b : "null";
        return *this;
    }
    Json& integer(const char* k, long long v) {
        item(k);
        out += std::to_string(v);
        return *this;
    }
    Json& boolean(const char* k, bool v) {
        item(k);
        out += v ? "true" : "false";
        return *this;
    }

  private:
    std::vector<bool> first_{true};
    void item(const char* k) {
        if (!first_.back())
            out += ',';
        first_.back() = false;
        if (k) {
            quote(k);
            out += ':';
        }
    }
    void quote(const std::string& v) {
        out += '"';
        for (unsigned char c : v) {
            switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    char b[8];
                    snprintf(b, sizeof b, "\\u%04x", c);
                    out += b;
                } else {
                    out += (char)c;
                }
            }
        }
        out += '"';
    }
};
} // namespace pulp::tools::editor_ab
