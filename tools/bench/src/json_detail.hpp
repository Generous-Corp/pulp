#pragma once
#include <choc/text/choc_JSON.h>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>

namespace pulp::bench::json_detail {
using Value = choc::value::Value;
using View = choc::value::ValueView;
inline Value object() {
    return choc::value::createObject("");
}
inline Value array() {
    return choc::value::createEmptyArray();
}
inline std::string text(const View& v) {
    if (!v.isString())
        throw std::invalid_argument("expected JSON string");
    return std::string(v.getString());
}
inline double number(const View& v) {
    double n;
    if (v.isFloat64())
        n = v.getFloat64();
    else if (v.isFloat32())
        n = v.getFloat32();
    else if (v.isInt32())
        n = static_cast<double>(v.getInt32());
    else if (v.isInt64())
        n = static_cast<double>(v.getInt64());
    else
        throw std::invalid_argument("expected JSON number");
    if (!std::isfinite(n))
        throw std::invalid_argument("non-finite number");
    return n;
}
inline std::int64_t integer(const View& v) {
    if (!v.isInt())
        throw std::invalid_argument("expected JSON integer");
    return v.isInt32() ? static_cast<std::int64_t>(v.getInt32()) : v.getInt64();
}
inline int small_int(const View& v) {
    auto n = integer(v);
    if (n < 0 || n > std::numeric_limits<int>::max())
        throw std::invalid_argument("integer out of range");
    return static_cast<int>(n);
}
inline bool boolean(const View& v) {
    if (!v.isBool())
        throw std::invalid_argument("expected JSON bool");
    return v.getBool();
}
inline View member(const View& v, const char* key) {
    if (!v.isObject() || !v.hasObjectMember(key))
        throw std::invalid_argument(std::string("missing member: ") + key);
    return v[key];
}
inline Value parse(const std::string& s) {
    // Wrapping also rejects a second top-level value or trailing garbage.
    auto wrapped = choc::json::parse("[" + s + "]");
    if (wrapped.size() != 1)
        throw std::invalid_argument("expected one JSON document");
    return Value(wrapped[0]);
}
inline std::string dump(const View& v) {
    return choc::json::toString(v, true) + "\n";
}
inline std::string compact(const View& v) {
    return choc::json::toString(v, false);
}
inline Value embedded(const std::string& s, bool is_array = false) {
    auto v = parse(s);
    if (is_array ? !v.isArray() : !v.isObject())
        throw std::invalid_argument("wrong embedded JSON type");
    return v;
}
template <typename T> Value nullable(const std::optional<T>& v) {
    if (!v)
        return {};
    return Value(*v);
}
inline std::optional<double> maybe_number(const View& v) {
    if (v.isVoid())
        return {};
    return number(v);
}
inline std::optional<bool> maybe_bool(const View& v) {
    if (v.isVoid())
        return {};
    return boolean(v);
}
inline void require_array(const View& v, std::uint32_t limit = 100'000) {
    if (!v.isArray() || v.size() > limit)
        throw std::invalid_argument("invalid or oversized array");
}
} // namespace pulp::bench::json_detail
