#include <pulp/state/properties_file.hpp>
#include <pulp/platform/special_dir.hpp>
#include <pulp/runtime/json_text.hpp>
#include <cerrno>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <filesystem>
#include <new>

namespace pulp::state {

// ── PropertiesFile ──────────────────────────────────────────────────────

static bool parse_property_int(const std::string& text, int64_t& out) {
    if (text.empty()) return false;
    char* end = nullptr;
    errno = 0;
    long long value = std::strtoll(text.c_str(), &end, 10);
    if (end == text.c_str()) return false;
    if (errno == ERANGE) return false;
    while (*end != '\0') {
        if (!std::isspace(static_cast<unsigned char>(*end))) return false;
        ++end;
    }
    out = static_cast<int64_t>(value);
    return true;
}

static bool parse_property_double(const std::string& text, double& out) {
    if (text.empty()) return false;
    char* end = nullptr;
    double value = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || !std::isfinite(value)) return false;
    while (*end != '\0') {
        if (!std::isspace(static_cast<unsigned char>(*end))) return false;
        ++end;
    }
    out = value;
    return true;
}

bool PropertiesFile::load(std::string_view path) {
    unread_ = true; // until there is an answer, save() leaves the file alone
    try {
        path_ = std::string(path);
        if (std::ifstream file(path_); file) {
            const std::string content((std::istreambuf_iterator<char>(file)),
                                      std::istreambuf_iterator<char>());
            decltype(values_) values;
            if (!content.empty()) {
                auto json = choc::json::parse(content);
                if (!json.isObject())
                    return unread_ = false;

                for (uint32_t i = 0; i < json.size(); ++i) {
                    auto member = json.getObjectMemberAt(i);
                    std::string key(member.name);

                    if (member.value.isString())
                        values[key] = std::string(member.value.getString());
                    else if (member.value.isBool())
                        values[key] = member.value.getBool() ? "true" : "false";
                    else if (member.value.isInt32())
                        values[key] = std::to_string(member.value.getInt32());
                    else if (member.value.isInt64())
                        values[key] = std::to_string(member.value.getInt64());
                    else if (member.value.isFloat64())
                        values[key] = std::to_string(member.value.getFloat64());
                }
            }
            values_.swap(values);
            unread_ = false;
            return true;
        }
    } catch (const std::bad_alloc&) {
        return false;
    } catch (...) { // not JSON
    }
    return unread_ = false;
}

bool PropertiesFile::save(std::string_view path) try {
    if (unread_)
        return false;
    path_ = std::string(path);
    return save_to(path_);
} catch (const std::bad_alloc&) {
    return false;
}

bool PropertiesFile::save() const {
    if (unread_ || path_.empty())
        return false;
    return save_to(path_);
}

bool PropertiesFile::save_to(const std::string& dest) const try {
    auto parent = std::filesystem::path(dest).parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
    }
    auto obj = choc::value::createObject("settings");
    for (auto& [key, value] : values_)
        obj.addMember(key, value);
    const std::string json = runtime::json_text(obj, true);

    // Atomic save: write to a sibling temp file, fully flush it, then rename it
    // onto the destination. A crash, power loss, or full disk mid-write
    // therefore leaves the previously-saved settings intact rather than
    // truncating them — settings/preset files are user data, so a partial
    // write must never clobber a known-good file. Mirrors the temp-then-rename
    // convention already used by skp_capture and waveform_overview_cache.
    const std::string tmp_path = dest + ".tmp";
    {
        std::ofstream file(tmp_path);
        if (!file) return false;
        file << json;
        file.flush();
        if (!file.good()) {
            file.close();
            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);
            return false;
        }
    }  // ofstream destructor closes the temp file before the rename.

    std::error_code ec;
    std::filesystem::rename(tmp_path, dest, ec);
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp_path, rm_ec);
        return false;
    }
    return true;
} catch (const std::bad_alloc&) {
    return false; // out of memory: the file on disk is as it was
}

std::optional<std::string> PropertiesFile::get_string(std::string_view key) const {
    auto it = values_.find(key);
    if (it == values_.end()) return std::nullopt;
    return it->second;
}

void PropertiesFile::set_string(std::string_view key, std::string_view value) {
    values_[std::string(key)] = std::string(value);
}

std::optional<int64_t> PropertiesFile::get_int(std::string_view key) const {
    auto it = values_.find(key);
    if (it == values_.end()) return std::nullopt;
    int64_t value = 0;
    if (parse_property_int(it->second, value)) return value;
    return std::nullopt;
}

void PropertiesFile::set_int(std::string_view key, int64_t value) {
    values_[std::string(key)] = std::to_string(value);
}

std::optional<double> PropertiesFile::get_double(std::string_view key) const {
    auto it = values_.find(key);
    if (it == values_.end()) return std::nullopt;
    double value = 0.0;
    if (parse_property_double(it->second, value)) return value;
    return std::nullopt;
}

void PropertiesFile::set_double(std::string_view key, double value) {
    values_[std::string(key)] = std::to_string(value);
}

std::optional<bool> PropertiesFile::get_bool(std::string_view key) const {
    auto it = values_.find(key);
    if (it == values_.end()) return std::nullopt;
    return it->second == "true" || it->second == "1";
}

void PropertiesFile::set_bool(std::string_view key, bool value) {
    values_[std::string(key)] = value ? "true" : "false";
}

void PropertiesFile::remove(std::string_view key) {
    auto it = values_.find(key);
    if (it != values_.end()) values_.erase(it);
}

bool PropertiesFile::contains(std::string_view key) const {
    return values_.find(key) != values_.end();
}

void PropertiesFile::clear() {
    values_.clear();
}

std::vector<std::string> PropertiesFile::keys() const {
    std::vector<std::string> result;
    result.reserve(values_.size());
    for (auto& [k, v] : values_)
        result.push_back(k);
    return result;
}

// ── ApplicationProperties ───────────────────────────────────────────────

ApplicationProperties::ApplicationProperties(std::string_view app_name)
    : app_name_(app_name) {}

void ApplicationProperties::load() {
    // Making a path can throw: until a file has been read, it is not saved over.
    user_.unread_ = common_.unread_ = true;
    auto user_dir = user_settings_dir(app_name_);
    auto common_dir = common_settings_dir(app_name_);

    user_.load(user_dir + "/settings.json");
    common_.load(common_dir + "/settings.json");
}

bool ApplicationProperties::save() {
    // Both paths first: once the user file is written, nothing may throw.
    const auto user_file = user_settings_dir(app_name_) + "/settings.json";
    const auto common_file = common_settings_dir(app_name_) + "/settings.json";

    const bool saved = user_.save(user_file);
    common_.save(common_file);
    return saved;
}

std::string ApplicationProperties::user_settings_dir(std::string_view app_name) {
    namespace plat = pulp::platform;
#ifdef __APPLE__
    // Preferences, not Application Support: existing settings files live here.
    const auto home = plat::special_dir(plat::SpecialDir::home);
    if (!home.empty())
        return (home / "Library" / "Preferences" / std::string(app_name)).string();
    return "/tmp/" + std::string(app_name);
#else
    const auto config = plat::special_dir(plat::SpecialDir::config);
    if (!config.empty())
        return (config / std::string(app_name)).string();
#ifdef _WIN32
    return "C:\\Users\\Public\\" + std::string(app_name);
#else
    return "/tmp/" + std::string(app_name);
#endif
#endif
}

std::string ApplicationProperties::common_settings_dir(std::string_view app_name) {
#if defined(__APPLE__) || defined(_WIN32)
    namespace plat = pulp::platform;
    const auto shared = plat::special_dir(plat::SpecialDir::app_data_shared);
    if (!shared.empty())
        return (shared / std::string(app_name)).string();
#endif
#if defined(__APPLE__)
    return "/Library/Application Support/" + std::string(app_name);
#elif defined(_WIN32)
    return "C:\\ProgramData\\" + std::string(app_name);
#else
    return "/etc/" + std::string(app_name);
#endif
}

}  // namespace pulp::state
