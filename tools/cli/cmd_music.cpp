// `pulp music`: data-only music rule validation entry point.

#include "cli_common.hpp"

#include <choc/text/choc_JSON.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using Value = choc::value::ValueView;

void usage(std::ostream& out) {
    out << "Usage: pulp music rules check <file> [--json]\n"
           "       pulp music --help\n\n"
           "Validate a deterministic, data-only music rule file.\n";
}

struct Finding {
    std::string code;
    std::string field;
    std::string message;
};

// Keep both the count and individual field paths bounded for malformed rule files.
class Findings {
  public:
    void push_back(Finding finding) {
        if (values_.size() >= kLimit)
            return;
        if (values_.size() == kLimit - 1) {
            values_.push_back({"diagnostics_truncated", "$", "additional diagnostics omitted"});
            return;
        }
        // Omit an oversized path whole so a UTF-8 code point is never split.
        if (finding.field.size() > 256)
            finding.field = "$.[field path omitted: exceeds 256 bytes]";
        values_.push_back(std::move(finding));
    }
    bool empty() const {
        return values_.empty();
    }
    std::size_t size() const {
        return values_.size();
    }
    const Finding& front() const {
        return values_.front();
    }
    const Finding& operator[](std::size_t index) const {
        return values_[index];
    }

  private:
    static constexpr std::size_t kLimit = 64;
    std::vector<Finding> values_;
};

bool object_has_only(const Value& value, std::initializer_list<std::string_view> allowed,
                     std::string_view prefix, Findings& findings) {
    if (!value.isObject())
        return false;
    std::set<std::string> names;
    for (const auto name : allowed)
        names.emplace(name);
    bool ok = true;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const auto member = value.getObjectMemberAt(i);
        const std::string name(member.name);
        if (!names.contains(name)) {
            findings.push_back({"unknown_field", std::string(prefix) + "." + name,
                                "field is not part of pulp.music.rule-file.v1"});
            ok = false;
        }
    }
    return ok;
}

bool required(const Value& value, std::string_view name, std::string_view prefix,
              Findings& findings) {
    if (!value.hasObjectMember(name)) {
        findings.push_back({"missing_field", std::string(prefix) + "." + std::string(name),
                            "required field is missing"});
        return false;
    }
    return true;
}

bool number_between(const Value& value, double lo, double hi, std::string field, Findings& findings,
                    bool exclusive_lo = false) {
    if (!value.isFloat() && !value.isInt()) {
        findings.push_back({"wrong_type", std::move(field), "expected a number"});
        return false;
    }
    const double number =
        value.isInt() ? static_cast<double>(value.getInt64()) : value.get<double>();
    const bool low_ok = exclusive_lo ? number > lo : number >= lo;
    if (!std::isfinite(number) || !low_ok || number > hi) {
        findings.push_back(
            {"out_of_range", std::move(field), "number is outside its allowed range"});
        return false;
    }
    return true;
}

double as_number(const Value& value) {
    return value.isInt() ? static_cast<double>(value.getInt64()) : value.get<double>();
}

bool integer_between(const Value& value, std::int64_t lo, std::int64_t hi, std::string field,
                     Findings& findings) {
    if (!value.isInt()) {
        findings.push_back({"wrong_type", std::move(field), "expected an integer"});
        return false;
    }
    const auto number = value.getInt64();
    if (number < lo || number > hi) {
        findings.push_back(
            {"out_of_range", std::move(field), "integer is outside its allowed range"});
        return false;
    }
    return true;
}

Findings validate_rule(const Value& root) {
    Findings findings;
    if (!root.isObject()) {
        findings.push_back({"invalid_document", "$", "rule file must contain an object"});
        return findings;
    }
    object_has_only(root,
                    {"schema_version", "name", "seed", "tempo_bpm", "swing", "bars", "scale",
                     "chord_progression", "voices"},
                    "$", findings);
    if (required(root, "schema_version", "$", findings))
        integer_between(root["schema_version"], 1, 1, "$.schema_version", findings);
    if (required(root, "name", "$", findings) &&
        (!root["name"].isString() || root["name"].getString().empty()))
        findings.push_back({"wrong_type", "$.name", "name must be a non-empty string"});
    if (root.hasObjectMember("seed"))
        integer_between(root["seed"], 0, 0x7fffffffffffffffLL, "$.seed", findings);

    if (required(root, "tempo_bpm", "$", findings)) {
        const auto tempo = root["tempo_bpm"];
        object_has_only(tempo, {"min", "max"}, "$.tempo_bpm", findings);
        if (!tempo.isObject()) {
            findings.push_back({"wrong_type", "$.tempo_bpm", "tempo_bpm must be an object"});
        } else if (required(tempo, "min", "$.tempo_bpm", findings) &&
                   required(tempo, "max", "$.tempo_bpm", findings)) {
            const bool min_ok =
                number_between(tempo["min"], 20.0, 300.0, "$.tempo_bpm.min", findings, true);
            const bool max_ok =
                number_between(tempo["max"], 20.0, 300.0, "$.tempo_bpm.max", findings, true);
            if (min_ok && max_ok && as_number(tempo["min"]) > as_number(tempo["max"]))
                findings.push_back({"out_of_range", "$.tempo_bpm", "min must not exceed max"});
        }
    }
    if (required(root, "swing", "$", findings))
        number_between(root["swing"], 0.0, 1.0, "$.swing", findings);
    std::int64_t bars = 0;
    if (required(root, "bars", "$", findings) &&
        integer_between(root["bars"], 1, 256, "$.bars", findings))
        bars = root["bars"].getInt64();

    if (required(root, "scale", "$", findings)) {
        const auto scale = root["scale"];
        object_has_only(scale, {"root", "mode"}, "$.scale", findings);
        if (!scale.isObject())
            findings.push_back({"wrong_type", "$.scale", "scale must be an object"});
        else {
            if (required(scale, "root", "$.scale", findings) && !scale["root"].isString())
                findings.push_back({"wrong_type", "$.scale.root", "root must be a string"});
            if (required(scale, "mode", "$.scale", findings) && !scale["mode"].isString())
                findings.push_back({"wrong_type", "$.scale.mode", "mode must be a string"});
        }
    }

    if (required(root, "chord_progression", "$", findings)) {
        const auto progression = root["chord_progression"];
        if (!progression.isArray() || progression.size() == 0 || progression.size() > 64) {
            findings.push_back(
                {"out_of_range", "$.chord_progression", "expected 1 to 64 chord entries"});
        } else {
            std::int64_t progression_bars = 0;
            for (std::size_t i = 0; i < progression.size(); ++i) {
                const auto chord = progression[static_cast<std::uint32_t>(i)];
                const auto prefix = "$.chord_progression[" + std::to_string(i) + "]";
                object_has_only(chord, {"symbol", "bars"}, prefix, findings);
                if (!chord.isObject()) {
                    findings.push_back({"wrong_type", prefix, "chord entry must be an object"});
                    continue;
                }
                if (required(chord, "symbol", prefix, findings) &&
                    (!chord["symbol"].isString() || chord["symbol"].getString().empty()))
                    findings.push_back(
                        {"wrong_type", prefix + ".symbol", "symbol must be non-empty"});
                if (required(chord, "bars", prefix, findings) &&
                    integer_between(chord["bars"], 1, 16, prefix + ".bars", findings))
                    progression_bars += chord["bars"].getInt64();
            }
            if (bars > 0 && progression_bars != bars)
                findings.push_back(
                    {"bars_mismatch", "$.chord_progression", "chord bars must equal bars"});
        }
    }

    if (required(root, "voices", "$", findings)) {
        const auto voices = root["voices"];
        constexpr std::array<std::string_view, 5> names{"kick", "snare", "hat", "bass", "arp"};
        if (!voices.isObject()) {
            findings.push_back({"wrong_type", "$.voices", "voices must be an object"});
        } else {
            object_has_only(voices, {"kick", "snare", "hat", "bass", "arp"}, "$.voices", findings);
            for (const auto name : names) {
                if (!required(voices, name, "$.voices", findings))
                    continue;
                const auto voice = voices[name];
                const auto prefix = "$.voices." + std::string(name);
                object_has_only(voice, {"density", "steps", "accent", "rest_probability"}, prefix,
                                findings);
                if (!voice.isObject()) {
                    findings.push_back({"wrong_type", prefix, "voice must be an object"});
                    continue;
                }
                if (required(voice, "density", prefix, findings))
                    number_between(voice["density"], 0.0, 1.0, prefix + ".density", findings);
                if (required(voice, "steps", prefix, findings))
                    integer_between(voice["steps"], 1, 64, prefix + ".steps", findings);
                if (required(voice, "accent", prefix, findings))
                    number_between(voice["accent"], 0.0, 1.0, prefix + ".accent", findings);
                if (voice.hasObjectMember("rest_probability"))
                    number_between(voice["rest_probability"], 0.0, 1.0,
                                   prefix + ".rest_probability", findings);
            }
        }
    }
    return findings;
}

int cmd_music_rules_check(const std::vector<std::string>& args) {
    if (args.size() < 3 || args.size() > 4 || (args.size() == 4 && args[3] != "--json") ||
        args[2].starts_with("-")) {
        usage(std::cerr);
        return 2;
    }
    const std::string path = args[2];
    const bool json = args.size() == 4;
    const auto file_error = [&](const char* code, const char* message) {
        if (json)
            std::cout << "{\"valid\":false,\"code\":\"" << code << "\"}\n";
        else
            std::cerr << "pulp music: " << message << ": " << path << '\n';
        return 1;
    };
    // Rule documents are regular files; opening a pipe can block before any read limit applies.
    std::error_code error;
    if (!fs::is_regular_file(path, error))
        return file_error("file_unreadable", "cannot read rule file");
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return file_error("file_unreadable", "cannot read rule file");
    constexpr std::size_t kMaxInputBytes = 1024 * 1024;
    std::string input(kMaxInputBytes + 1, '\0');
    file.read(input.data(), static_cast<std::streamsize>(input.size()));
    if (file.bad())
        return file_error("file_unreadable", "cannot read rule file");
    const auto bytes = static_cast<std::size_t>(file.gcount());
    if (bytes > kMaxInputBytes)
        return file_error("file_too_large", "rule file exceeds 1 MiB");
    input.resize(bytes);
    try {
        const auto owned = choc::json::parse(input);
        const auto findings = validate_rule(owned);
        if (json) {
            std::cout << "{\"valid\":" << (findings.empty() ? "true" : "false") << ",\"code\":\""
                      << (findings.empty() ? "ok" : findings.front().code) << "\",\"findings\":[";
            for (std::size_t i = 0; i < findings.size(); ++i) {
                if (i)
                    std::cout << ',';
                const auto quote = [](const std::string& value) {
                    return choc::json::getEscapedQuotedString(value);
                };
                std::cout << "{\"code\":" << quote(findings[i].code)
                          << ",\"field\":" << quote(findings[i].field)
                          << ",\"message\":" << quote(findings[i].message) << "}";
            }
            std::cout << "]}\n";
        } else if (findings.empty()) {
            std::cout << "valid: true\n";
        } else {
            std::cerr << "pulp music: " << findings.front().field << ": "
                      << findings.front().message << '\n';
        }
        return findings.empty() ? 0 : 1;
    } catch (const std::exception& error) {
        if (json)
            std::cout << "{\"valid\":false,\"code\":\"invalid_json\"}\n";
        else
            std::cerr << "pulp music: invalid JSON: " << error.what() << '\n';
        return 1;
    }
}

} // namespace

int cmd_music(const std::vector<std::string>& args) {
    if (args.empty() || args[0] == "--help" || args[0] == "-h" || args[0] == "help") {
        usage(std::cout);
        return 0;
    }
    if (args[0] == "rules" && args.size() >= 2 && args[1] == "check")
        return cmd_music_rules_check(args);
    usage(std::cerr);
    return 2;
}
