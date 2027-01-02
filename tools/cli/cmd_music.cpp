// `pulp music`: data-only music rule validation entry point.

#include "cli_common.hpp"

#include <choc/text/choc_JSON.h>
#include <pulp/audio/audio_file.hpp>
#include <pulp/signal/drum/engine_registry.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <optional>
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
           "       pulp music drum hit (--voice <id-or-alias> | --engine <id-or-alias>) "
           "[--tone T] [--decay D] [--snap S] [--noise N] [--pitch-drop P] "
           "[--velocity V] [--seconds S] [--sample-rate Hz] -o <out.wav> [--json]\n"
           "       pulp music --help\n\n"
           "Validate a music rule file or render one synthesized drum hit.\n";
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
        if (values_.size() == kLimit) {
            values_.back() = {"diagnostics_truncated", "$", "additional diagnostics omitted"};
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

std::optional<std::string> option_value(const std::vector<std::string>& args,
                                        std::string_view name) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i)
        if (args[i] == name)
            return args[i + 1];
    return std::nullopt;
}

bool parse_u64(std::string_view text, std::uint64_t& result) {
    const auto* first = text.data();
    const auto* last = first + text.size();
    const auto parsed = std::from_chars(first, last, result);
    return parsed.ec == std::errc{} && parsed.ptr == last;
}

struct DrumHitControls {
    std::optional<double> tone;
    std::optional<double> decay;
    std::optional<double> snap;
    std::optional<double> noise;
    std::optional<double> pitch_drop;
};

bool parse_normalized_control(const std::vector<std::string>& args, std::string_view flag,
                              std::optional<double>& destination) {
    if (const auto value = option_value(args, flag)) {
        double parsed = 0.0;
        if (!parse_double_arg(*value, std::string(flag).c_str(), parsed) || parsed < 0.0 ||
            parsed > 1.0) {
            std::cerr << "pulp music drum hit: " << flag << " must be 0..1\n";
            return false;
        }
        destination = parsed;
    }
    return true;
}

bool apply_drum_hit_controls(pulp::signal::drum::EngineId engine, pulp::signal::drum::Voice& voice,
                             const DrumHitControls& controls, double sample_rate) {
    using namespace pulp::signal::drum;

    switch (engine) {
    case EngineId::kick_oscillator:
    case EngineId::kick_resonant:
    case EngineId::kick_circuit: {
        if (controls.pitch_drop && engine != EngineId::kick_oscillator)
            return false;
        auto& kick = static_cast<KickVoice&>(voice);
        if (controls.tone)
            kick.set_tune_hz(20.0 + *controls.tone * 380.0);
        if (controls.decay) {
            if (engine == EngineId::kick_circuit)
                kick.set_circuit_feedback(*controls.decay);
            else
                kick.set_body_decay_ms(10.0 + *controls.decay * 3990.0);
        }
        if (controls.snap)
            kick.set_click_level(*controls.snap);
        if (controls.noise)
            kick.set_noise_level(*controls.noise);
        if (controls.pitch_drop)
            kick.set_pitch_sweep_octaves(*controls.pitch_drop * 6.0);
        return true;
    }
    case EngineId::snare: {
        auto& snare = static_cast<SnareVoice&>(voice);
        if (controls.tone)
            snare.set_tune_hz(60.0 + *controls.tone * 740.0);
        if (controls.decay)
            snare.set_tone_decay_ms(5.0 + *controls.decay * 1995.0);
        if (controls.snap)
            snare.set_snap_level(*controls.snap);
        if (controls.noise)
            snare.set_noise_level(*controls.noise);
        if (controls.pitch_drop)
            snare.set_pitch_sweep_octaves(*controls.pitch_drop * 4.0);
        return true;
    }
    case EngineId::hat: {
        if (controls.pitch_drop)
            return false;
        auto& hat = static_cast<HatVoice&>(voice);
        if (controls.tone) {
            // Keep the fundamental adjustable at the lowest supported sample rate.
            const auto max_tune = std::min(4000.0, 0.49 * sample_rate);
            hat.set_tune_hz(40.0 + *controls.tone * (max_tune - 40.0));
        }
        if (controls.decay)
            hat.set_decay_ms(5.0 + *controls.decay * 7995.0);
        if (controls.snap)
            hat.set_grit(*controls.snap);
        if (controls.noise)
            hat.set_metal(1.0 - *controls.noise);
        return true;
    }
    case EngineId::tom_generic:
    case EngineId::tom_simmons: {
        auto& tom = static_cast<TomVoice&>(voice);
        if (controls.tone)
            tom.set_tune_hz(30.0 + *controls.tone * 1170.0);
        if (controls.decay)
            tom.set_decay_ms(10.0 + *controls.decay * 3990.0);
        if (controls.snap)
            tom.set_click_level(*controls.snap);
        if (controls.noise)
            tom.set_noise_balance(*controls.noise);
        if (controls.pitch_drop)
            tom.set_bend_octaves(*controls.pitch_drop * 6.0);
        return true;
    }
    case EngineId::clap: {
        if (controls.pitch_drop)
            return false;
        auto& clap = static_cast<ClapVoice&>(voice);
        if (controls.tone) {
            clap.set_body_level(0.2);
            clap.set_body_hz(40.0 + *controls.tone * 1960.0);
        }
        if (controls.decay)
            clap.set_tail_decay_ms(10.0 + *controls.decay * 2990.0);
        if (controls.snap)
            clap.set_burst_count(
                1 + static_cast<int>(std::lround(*controls.snap * (ClapVoice::max_bursts - 1))));
        if (controls.noise)
            clap.set_tail_level(*controls.noise);
        return true;
    }
    default:
        return !controls.tone && !controls.decay && !controls.snap && !controls.noise &&
               !controls.pitch_drop;
    }
}

int cmd_music_drum_hit(const std::vector<std::string>& args) {
    if (args.size() == 3 && (args[2] == "--help" || args[2] == "-h")) {
        usage(std::cout);
        return 0;
    }

    const auto engine_arg = option_value(args, "--engine");
    const auto voice_arg = option_value(args, "--voice");
    if (engine_arg && voice_arg) {
        std::cerr << "pulp music drum hit: choose exactly one of --engine or --voice\n";
        return 2;
    }
    std::string engine_name_value = engine_arg ? *engine_arg : voice_arg.value_or("");
    if (engine_name_value == "kick")
        engine_name_value = "kick.oscillator";
    else if (engine_name_value == "tom")
        engine_name_value = "tom.generic";
    else if (engine_name_value == "cymbal")
        engine_name_value = "cymbal.comb";
    else if (engine_name_value == "membrane")
        engine_name_value = "membrane.modal";
    else if (engine_name_value == "string")
        engine_name_value = "string.karplus-strong";
    else if (engine_name_value == "zap")
        engine_name_value = "zap.cz";
    const auto engine_name = engine_name_value.empty()
                                 ? std::optional<std::string>{}
                                 : std::optional<std::string>{engine_name_value};
    const auto output = option_value(args, "-o");
    if (!output) {
        std::cerr << "pulp music drum hit: missing -o\n";
        return 2;
    }
    if (output->empty()) {
        std::cerr << "pulp music drum hit: output path must not be empty\n";
        return 2;
    }
    if (!engine_name || engine_name->empty()) {
        std::cerr << "pulp music drum hit: --engine or --voice is required\n";
        return 2;
    }
    const std::array<std::string_view, 11> options{
        "--engine", "--voice", "--velocity", "--seconds", "--sample-rate", "-o",
        "--tone",   "--decay", "--snap",     "--noise",   "--pitch-drop"};
    std::set<std::string_view> seen;
    bool json = false;
    for (std::size_t i = 2; i < args.size(); ++i) {
        const auto token = std::string_view(args[i]);
        if (token == "--json") {
            if (json) {
                std::cerr << "pulp music drum hit: duplicate option --json\n";
                return 2;
            }
            json = true;
            continue;
        }
        const auto known = std::find(options.begin(), options.end(), token) != options.end();
        if (!known) {
            std::cerr << "pulp music drum hit: unknown option " << token << '\n';
            return 2;
        }
        if (!seen.insert(token).second) {
            std::cerr << "pulp music drum hit: duplicate option " << token << '\n';
            return 2;
        }
        if (i + 1 >= args.size() || args[i + 1].starts_with("--") || args[i + 1] == "-o") {
            std::cerr << "pulp music drum hit: missing value for " << token << '\n';
            return 2;
        }
        ++i;
    }
    const auto* metadata = pulp::signal::drum::find_engine(*engine_name);
    if (!metadata) {
        std::cerr << "pulp music drum hit: unknown engine " << *engine_name << '\n';
        return 2;
    }
    if (!metadata->available) {
        std::cerr << "pulp music drum hit: engine " << *engine_name
                  << " is unavailable: " << metadata->lineage << '\n';
        return 2;
    }

    double velocity = metadata->id == pulp::signal::drum::EngineId::kick_oscillator ? 0.85 : 1.0;
    if (const auto value = option_value(args, "--velocity")) {
        if (!parse_double_arg(*value, "--velocity", velocity) || velocity < 0.0 || velocity > 1.0) {
            std::cerr << "pulp music drum hit: --velocity must be 0..1\n";
            return 2;
        }
    }
    double seconds = 1.0;
    if (const auto value = option_value(args, "--seconds")) {
        if (!parse_double_arg(*value, "--seconds", seconds) || seconds <= 0.0 || seconds > 30.0) {
            std::cerr << "pulp music drum hit: --seconds must be >0 and <=30\n";
            return 2;
        }
    }
    std::uint64_t sample_rate = 48000;
    if (const auto value = option_value(args, "--sample-rate")) {
        if (!parse_u64(*value, sample_rate) || sample_rate < 8000 || sample_rate > 192000) {
            std::cerr << "pulp music drum hit: --sample-rate must be 8000..192000\n";
            return 2;
        }
    }
    DrumHitControls controls;
    if (!parse_normalized_control(args, "--tone", controls.tone) ||
        !parse_normalized_control(args, "--decay", controls.decay) ||
        !parse_normalized_control(args, "--snap", controls.snap) ||
        !parse_normalized_control(args, "--noise", controls.noise) ||
        !parse_normalized_control(args, "--pitch-drop", controls.pitch_drop))
        return 2;
    const auto frame_count = static_cast<std::uint64_t>(std::ceil(seconds * sample_rate));
    if (frame_count == 0 || frame_count > 192000u * 30u) {
        std::cerr << "pulp music drum hit: requested render is too large\n";
        return 2;
    }
    auto voice = pulp::signal::drum::create_engine(metadata->id);
    if (!voice) {
        std::cerr << "pulp music drum hit: engine " << *engine_name
                  << " has no available implementation\n";
        return 2;
    }
    if (!apply_drum_hit_controls(metadata->id, *voice, controls,
                                 static_cast<double>(sample_rate))) {
        std::cerr << "pulp music drum hit: one or more named controls are unsupported for "
                  << *engine_name << '\n';
        return 2;
    }
    voice->prepare(static_cast<double>(sample_rate));
    voice->note_on(static_cast<float>(velocity));
    pulp::audio::AudioFileData audio;
    audio.sample_rate = static_cast<std::uint32_t>(sample_rate);
    audio.channels.emplace_back(static_cast<std::size_t>(frame_count), 0.0f);
    for (std::size_t offset = 0; offset < audio.channels.front().size();) {
        const auto count =
            static_cast<int>(std::min<std::size_t>(256, audio.channels.front().size() - offset));
        voice->process(audio.channels.front().data() + offset, count);
        offset += static_cast<std::size_t>(count);
    }
    if (!pulp::audio::write_wav_file(*output, audio, pulp::audio::WavBitDepth::Float32)) {
        std::cerr << "pulp music drum hit: cannot write " << *output << '\n';
        return 1;
    }
    if (json) {
        auto result = choc::value::createObject("DrumHitResult");
        result.setMember("engine", *engine_name);
        result.setMember("velocity", velocity);
        result.setMember("sample_rate", static_cast<std::int64_t>(sample_rate));
        result.setMember("frames", static_cast<std::int64_t>(frame_count));
        result.setMember("output", *output);
        std::cout << choc::json::toString(result, false) << '\n';
    } else {
        std::cout << "wrote drum hit " << *engine_name << " (" << frame_count << " frames) to "
                  << *output << '\n';
    }
    return 0;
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
    if (args[0] == "drum" && args.size() >= 2 && args[1] == "hit")
        return cmd_music_drum_hit(args);
    usage(std::cerr);
    return 2;
}
