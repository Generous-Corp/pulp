#include <pulp/audio/sample_bank.hpp>
#include <pulp/platform/special_dir.hpp>
#include <pulp/runtime/crypto.hpp>
#include <pulp/runtime/system.hpp>
#include <pulp/state/content_registry.hpp>

#include "content_copy.hpp"

#include <pulp/runtime/safe_relative_path.hpp>

#include <choc/text/choc_JSON.h>

#include <miniz.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <string_view>

namespace fs = std::filesystem;

namespace pulp::state {

namespace {

std::string read_text(const fs::path& path) {
    // Binary: the manifest digest must match the archive's raw bytes, and a
    // text-mode read on Windows would translate CRLF.
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open())
        return {};
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

bool write_text(const fs::path& path, const std::string& body) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    // Atomic write: stage to a sibling temp file, fully flush it, then rename it
    // onto the destination so a crash / power loss / full disk mid-write never
    // truncates an existing file (e.g. the content index). Mirrors
    // PropertiesFile::save_to and the skp_capture / waveform_overview_cache
    // temp-then-rename convention.
    fs::path tmp = path;
    tmp += ".tmp";
    {
        std::ofstream f(tmp);
        if (!f.is_open())
            return false;
        f << body;
        f.flush();
        if (!f.good()) {
            f.close();
            fs::remove(tmp, ec);
            return false;
        }
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        std::error_code rm_ec;
        fs::remove(tmp, rm_ec);
        return false;
    }
    return true;
}

std::string string_member(const choc::value::ValueView& object, std::string_view name) {
    auto value = object[name];
    return value.isString() ? std::string(value.getString()) : std::string{};
}

std::vector<std::string> string_array_member(const choc::value::ValueView& object,
                                             std::string_view name) {
    std::vector<std::string> out;
    auto value = object[name];
    if (!value.isArray())
        return out;
    for (uint32_t i = 0; i < value.size(); ++i) {
        auto item = value[i];
        if (item.isString())
            out.emplace_back(item.getString());
    }
    return out;
}

bool contains(const std::vector<std::string>& values, std::string_view needle) {
    return std::find(values.begin(), values.end(), needle) != values.end();
}

bool intersects(const std::vector<std::string>& a, const std::vector<std::string>& b) {
    for (const auto& value : a) {
        if (contains(b, value))
            return true;
    }
    return false;
}

bool safe_rel_path(const fs::path& rel) {
    return pulp::runtime::is_safe_relative_path(rel);
}

bool safe_id_component(std::string_view value) {
    if (value.empty() || value == "." || value == "..")
        return false;
    // The installer's stages and backups own this namespace.
    if (is_reserved_content_name(std::string(value)))
        return false;
    for (const unsigned char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '.' || c == '_' || c == '-')
            continue;
        return false;
    }
    return true;
}

bool path_within(const fs::path& path, const fs::path& root) {
    auto p = path.lexically_normal();
    auto r = root.lexically_normal();
    auto pit = p.begin();
    auto rit = r.begin();
    for (; rit != r.end(); ++rit, ++pit) {
        if (pit == p.end() || *pit != *rit)
            return false;
    }
    return true;
}

std::string json_escape(std::string_view s) {
    std::string out;
    for (char c : s) {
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
            out += c;
            break;
        }
    }
    return out;
}

std::string json_string(std::string_view s) {
    return "\"" + json_escape(s) + "\"";
}

std::string strings_json(const std::vector<std::string>& values) {
    std::string out = "[";
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i)
            out += ",";
        out += json_string(values[i]);
    }
    out += "]";
    return out;
}

std::string now_string() {
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &now);
#else
    gmtime_r(&now, &tm);
#endif
    char buf[32]{};
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

void append_files_under(const fs::path& pack_root, const std::vector<std::string>& declared_paths,
                        std::vector<fs::path>& out) {
    for (const auto& declared : declared_paths) {
        const auto path = pack_root / fs::path(declared);
        std::error_code ec;
        if (fs::is_regular_file(path, ec)) {
            out.push_back(path);
            continue;
        }
        if (!fs::is_directory(path, ec))
            continue;

        for (fs::recursive_directory_iterator it(path, ec), end; !ec && it != end;
             it.increment(ec)) {
            if (it->is_regular_file(ec))
                out.push_back(it->path());
        }
    }

    std::sort(out.begin(), out.end());
}

struct LocalContentManifest {
    fs::path source;
    fs::path root;
    bool archive = false;
    bool manifest_file = false;
    std::string json;
    std::string manifest_sha256;
    ContentPackInfo pack;
    std::vector<std::string> exported_kind_names;
    std::vector<std::string> exported_paths;
    std::vector<std::string> sample_bank_paths;
};

std::vector<fs::path> preset_files(const std::vector<fs::path>& paths) {
    std::vector<fs::path> out;
    std::copy_if(paths.begin(), paths.end(), std::back_inserter(out),
                 [](const fs::path& path) { return path.extension() == ".json"; });
    return out;
}

void validate_export_paths(const std::vector<std::string>& paths,
                           std::vector<std::string>& issues) {
    for (const auto& rel : paths) {
        if (!safe_rel_path(fs::path(rel)))
            issues.push_back("unsafe-export: " + rel);
    }
}

void validate_export_paths_exist(const fs::path& root, const std::vector<std::string>& paths,
                                 std::vector<std::string>& issues) {
    std::error_code ec;
    auto root_norm = fs::weakly_canonical(root, ec);
    if (ec)
        root_norm = root.lexically_normal();
    for (const auto& declared : paths) {
        const fs::path rel(declared);
        ec.clear();
        auto path = fs::weakly_canonical(root / rel, ec);
        if (ec)
            path = (root / rel).lexically_normal();
        if (!safe_rel_path(rel) || !path_within(path, root_norm) || !fs::exists(path)) {
            issues.push_back("missing-path: `" + rel.generic_string() +
                             "` references missing or unsafe path `" + rel.generic_string() + "`");
        }
    }
}

bool validate_sample_banks(const fs::path& root, const std::vector<std::string>& declared_paths,
                           std::vector<std::string>* copied_paths,
                           std::vector<std::string>& issues) {
    const auto validation = pulp::audio::validate_sample_bank_content(root, declared_paths);
    for (const auto& issue : validation.issues) {
        issues.push_back("sample-bank: `" + issue.manifest_path + "` " +
                         pulp::audio::sample_bank_status_name(issue.status) + " at " +
                         issue.field_path);
    }
    if (copied_paths) {
        for (const auto& sample_path : validation.sample_paths) {
            if (std::find(copied_paths->begin(), copied_paths->end(), sample_path) ==
                copied_paths->end())
                copied_paths->push_back(sample_path);
        }
    }
    return validation.valid();
}

fs::path temporary_content_validation_root() {
    static std::atomic<unsigned> sequence{0};
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    return fs::temp_directory_path() / ("pulp-content-runtime-validate-" + std::to_string(ticks) +
                                        "-" + std::to_string(sequence.fetch_add(1)));
}

bool validate_directory_entries(const fs::path& root, std::vector<std::string>& issues) {
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const auto rel = fs::relative(it->path(), root, ec);
        if (ec || !safe_rel_path(rel)) {
            issues.push_back("source-entry: unsafe path under content pack root");
            return false;
        }
        if (fs::is_symlink(it->symlink_status(ec))) {
            issues.push_back("source-entry: symlinks are not allowed in content packs");
            return false;
        }
    }
    if (ec) {
        issues.push_back("source-entry: failed to scan content pack root: " + ec.message());
        return false;
    }
    return true;
}

bool zip_read_file(mz_zip_archive& zip, const char* name, std::string& out) {
    size_t size = 0;
    void* data = mz_zip_reader_extract_file_to_heap(&zip, name, &size, MZ_ZIP_FLAG_CASE_SENSITIVE);
    if (!data)
        return false;
    out.assign(static_cast<const char*>(data), size);
    mz_free(data);
    return true;
}

bool archive_contains_path(const std::vector<std::string>& archived_payloads,
                           const fs::path& declared_path) {
    const auto normalized = declared_path.lexically_normal().generic_string();
    if (normalized.empty() || normalized == ".")
        return true;
    const auto prefix = normalized + "/";
    return std::any_of(archived_payloads.begin(), archived_payloads.end(), [&](const auto& file) {
        return file == normalized || file.rfind(prefix, 0) == 0;
    });
}

// Admit every entry's declared decompressed size against `limits` from the
// central directory alone. Returns false, with the offending entry named in
// `error`, before anything is inflated; the caller must not extract afterwards.
bool archive_fits_limits(mz_zip_archive& zip, const ContentInstallLimits& limits,
                         std::string& error) {
    ContentSizeBudget budget(limits);
    const auto count = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&zip, i, &stat) || stat.m_is_directory)
            continue;
        error = budget.admit(stat.m_filename, stat.m_uncomp_size);
        if (!error.empty())
            return false;
    }
    return true;
}

bool validate_archive_entries(const fs::path& archive, std::vector<std::string>& issues,
                              const std::vector<std::string>* required_paths = nullptr,
                              const ContentInstallLimits& limits = {}) {
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_file(&zip, archive.string().c_str(), 0)) {
        issues.push_back("archive-open: failed to open " + archive.string());
        return false;
    }

    // The size budget comes first: the hash check below inflates every declared
    // file onto the heap, so an oversized pack must be refused before it runs.
    std::string size_error;
    if (!archive_fits_limits(zip, limits, size_error)) {
        mz_zip_reader_end(&zip);
        issues.push_back(size_error);
        return false;
    }

    bool ok = true;
    std::vector<std::string> archived_payloads;
    // Digests are checked and entries extracted by index, and every entry must
    // have its own output path (an alias the destination volume folds is
    // refused when the extractor creates it exclusively).
    ArchiveOutputClaims outputs;
    const auto count = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&zip, i, &stat)) {
            issues.push_back("archive-entry: failed to read entry metadata");
            ok = false;
            continue;
        }
        const fs::path rel(stat.m_filename);
        if (!outputs.claim(rel.generic_string())) {
            issues.push_back("archive-entry: more than one entry extracts to `" +
                             rel.generic_string() + "`");
            ok = false;
        }
        if (!safe_rel_path(rel)) {
            issues.push_back("archive-entry: unsafe path `" + rel.generic_string() + "`");
            ok = false;
        }
        if (!stat.m_is_directory && rel.generic_string() != "files.sha256.json")
            archived_payloads.push_back(rel.generic_string());
    }

    if (required_paths) {
        for (const auto& required : *required_paths) {
            const fs::path rel(required);
            if (!safe_rel_path(rel) || !archive_contains_path(archived_payloads, rel)) {
                issues.push_back("missing-path: `" + rel.generic_string() +
                                 "` references missing or unsafe path `" + rel.generic_string() +
                                 "`");
                ok = false;
            }
        }
    }

    std::string sha_json;
    if (!zip_read_file(zip, "files.sha256.json", sha_json)) {
        issues.push_back("sha256: missing files.sha256.json");
        ok = false;
    } else {
        try {
            auto sha_root = choc::json::parse(sha_json);
            auto files = sha_root["files"];
            if (files.isObject()) {
                std::vector<std::pair<std::string, std::string>> digests;
                for (uint32_t i = 0; i < files.size(); ++i) {
                    const auto name = std::string(files.getObjectMemberAt(i).name);
                    auto value = files.getObjectMemberAt(i).value;
                    if (!value.isString() || !safe_rel_path(fs::path(name))) {
                        issues.push_back("sha256: invalid entry `" + name + "`");
                        ok = false;
                        continue;
                    }
                    digests.emplace_back(name, std::string(value.getString()));
                }
                // By index, the way extract_archive_content writes them.
                ok = verify_archive_entry_digests(&zip, digests, issues) && ok;
            } else {
                issues.push_back("sha256: invalid files.sha256.json");
                ok = false;
            }
        } catch (...) {
            issues.push_back("sha256: invalid files.sha256.json");
            ok = false;
        }
    }
    mz_zip_reader_end(&zip);
    return ok;
}

bool extract_archive_content(const fs::path& archive, const fs::path& dest_root, std::string& error,
                             const ContentInstallLimits& limits = {}) {
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_file(&zip, archive.string().c_str(), 0)) {
        error = "Failed to open archive " + archive.string();
        return false;
    }
    if (!archive_fits_limits(zip, limits, error)) {
        mz_zip_reader_end(&zip);
        return false;
    }

    std::error_code ec;
    fs::create_directories(dest_root, ec);
    if (ec) {
        mz_zip_reader_end(&zip);
        error = "Failed to create install root: " + ec.message();
        return false;
    }

    auto root_norm = fs::absolute(dest_root, ec).lexically_normal();
    if (ec)
        root_norm = dest_root.lexically_normal();
    const auto count = mz_zip_reader_get_num_files(&zip);
    ArchiveOutputClaims outputs;
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&zip, i, &stat))
            continue;
        // Directory entries are claimed too, before they are skipped.
        if (!outputs.claim(stat.m_filename)) {
            mz_zip_reader_end(&zip);
            error = std::string("Refusing archive: more than one entry extracts to `") +
                    stat.m_filename + "`";
            return false;
        }
        if (mz_zip_reader_is_file_a_directory(&zip, i))
            continue;
        const fs::path rel(stat.m_filename);
        if (!safe_rel_path(rel)) {
            mz_zip_reader_end(&zip);
            error = "Refusing unsafe archive path `" + rel.generic_string() + "`";
            return false;
        }
        auto dest = fs::absolute(dest_root / rel, ec).lexically_normal();
        if (ec)
            dest = (dest_root / rel).lexically_normal();
        if (!path_within(dest, root_norm)) {
            mz_zip_reader_end(&zip);
            error = "Refusing archive path outside install root `" + rel.generic_string() + "`";
            return false;
        }
        std::string entry_error;
        if (!extract_archive_entry_exclusive(&zip, i, dest, entry_error)) {
            mz_zip_reader_end(&zip);
            error = "Refusing archive: " + entry_error;
            return false;
        }
    }
    mz_zip_reader_end(&zip);
    return true;
}

bool copy_declared_content(const fs::path& source_root, const fs::path& dest_root,
                           const std::vector<std::string>& declared_paths, std::string& error) {
    return pulp::state::copy_content_pack_files(source_root, dest_root, declared_paths, error);
}

std::optional<ContentPackInfo> load_pack(const fs::path& root) {
    const auto manifest_text = read_text(root / "pulp.package.json");
    if (manifest_text.empty())
        return std::nullopt;

    try {
        auto json = choc::json::parse(manifest_text);
        auto kinds = string_array_member(json, "kind");
        if (!contains(kinds, "content-pack"))
            return std::nullopt;

        ContentPackInfo pack;
        pack.id = string_member(json, "id");
        pack.name = string_member(json, "name");
        pack.version = string_member(json, "version");
        pack.root = root;
        pack.kinds = std::move(kinds);
        pack.capabilities = string_array_member(json, "capabilities");

        auto exports = json["exports"];
        if (exports.isObject()) {
            const auto presets = string_array_member(exports, "presets");
            const auto themes = string_array_member(exports, "themes");
            const auto samples = string_array_member(exports, "samples");
            const auto sample_banks = string_array_member(exports, "sampleBanks");
            const auto wavetables = string_array_member(exports, "wavetables");
            std::vector<std::string> issues;
            validate_export_paths_exist(root, presets, issues);
            validate_export_paths_exist(root, themes, issues);
            validate_export_paths_exist(root, samples, issues);
            validate_export_paths_exist(root, sample_banks, issues);
            validate_export_paths_exist(root, wavetables, issues);
            if (!issues.empty())
                return std::nullopt;

            append_files_under(root, presets, pack.presets);
            append_files_under(root, themes, pack.themes);
            append_files_under(root, samples, pack.samples);
            append_files_under(root, sample_banks, pack.sample_banks);
            append_files_under(root, wavetables, pack.wavetables);
        }

        if (pack.id.empty() || pack.version.empty())
            return std::nullopt;
        pack.presets = preset_files(pack.presets);
        return pack;
    } catch (...) {
        return std::nullopt;
    }
}

std::vector<std::string> exported_kinds(const ContentPackInfo& pack) {
    std::vector<std::string> kinds;
    if (!pack.presets.empty())
        kinds.emplace_back("presets");
    if (!pack.themes.empty())
        kinds.emplace_back("themes");
    if (!pack.samples.empty())
        kinds.emplace_back("samples");
    if (!pack.sample_banks.empty())
        kinds.emplace_back("sample-banks");
    if (!pack.wavetables.empty())
        kinds.emplace_back("wavetables");
    return kinds;
}

/// Verifying an archive's sample banks requires unpacking it, so callers that
/// have already validated this exact input pass validate_archive_sample_banks
/// = false rather than paying for a second full extraction.
///
/// Verifying a directory's sample banks hashes every referenced sample. That is
/// right for validate/preview/install, but an inventory rebuild must not pay it
/// for the whole installed library — and must not drop a pack from the index
/// just because one of its samples was edited. Such callers pass
/// validate_directory_sample_banks = false.
std::optional<LocalContentManifest> load_local_content_manifest(
    const fs::path& input, std::vector<std::string>& issues,
    bool validate_archive_sample_banks = true, bool validate_directory_sample_banks = true,
    const ContentInstallLimits& limits = {}, const fs::path* extract_into = nullptr) {
    LocalContentManifest manifest;
    manifest.source = input;

    std::error_code ec;
    if (fs::is_directory(input, ec)) {
        manifest.root = input;
        manifest.json = read_text(input / "pulp.package.json");
        validate_directory_entries(input, issues);
    } else if (input.extension() == ".pulpcontent" || input.extension() == ".zip") {
        manifest.archive = true;
        mz_zip_archive zip{};
        if (!mz_zip_reader_init_file(&zip, input.string().c_str(), 0)) {
            issues.push_back("archive-open: failed to open " + input.string());
            return std::nullopt;
        }
        // Every entry, the manifest included, is admitted from the central
        // directory before anything is inflated onto the heap.
        std::string size_error;
        if (!archive_fits_limits(zip, limits, size_error)) {
            mz_zip_reader_end(&zip);
            issues.push_back(size_error);
            return std::nullopt;
        }
        if (!zip_read_file(zip, "pulp.package.json", manifest.json))
            issues.push_back("missing-field: pulp.package.json");
        mz_zip_reader_end(&zip);
    } else {
        manifest.manifest_file = true;
        manifest.root = input.parent_path();
        manifest.json = read_text(input);
    }

    if (manifest.json.empty()) {
        issues.push_back("missing-field: pulp.package.json");
        return std::nullopt;
    }
    manifest.manifest_sha256 = "sha256-" + pulp::runtime::sha256_hex(manifest.json);

    try {
        auto json = choc::json::parse(manifest.json);
        auto kinds = string_array_member(json, "kind");
        if (!contains(kinds, "content-pack"))
            issues.push_back("invalid-kind: content installer requires kind content-pack");

        manifest.pack.id = string_member(json, "id");
        manifest.pack.name = string_member(json, "name");
        manifest.pack.version = string_member(json, "version");
        manifest.pack.root = manifest.root;
        manifest.pack.kinds = std::move(kinds);
        manifest.pack.capabilities = string_array_member(json, "capabilities");

        if (manifest.pack.id.empty())
            issues.push_back("missing-field: id");
        if (manifest.pack.version.empty())
            issues.push_back("missing-field: version");
        if (!manifest.pack.id.empty() && !safe_id_component(manifest.pack.id))
            issues.push_back("invalid-id: content pack id is not a safe path component");
        if (!manifest.pack.version.empty() && !safe_id_component(manifest.pack.version))
            issues.push_back("invalid-version: content pack version is not a safe path component");

        auto exports = json["exports"];
        if (exports.isObject() && !manifest.archive) {
            const auto presets = string_array_member(exports, "presets");
            const auto themes = string_array_member(exports, "themes");
            const auto samples = string_array_member(exports, "samples");
            const auto sample_banks = string_array_member(exports, "sampleBanks");
            const auto wavetables = string_array_member(exports, "wavetables");
            const auto licenses = string_array_member(exports, "licenses");
            manifest.exported_paths.insert(manifest.exported_paths.end(), presets.begin(),
                                           presets.end());
            manifest.exported_paths.insert(manifest.exported_paths.end(), themes.begin(),
                                           themes.end());
            manifest.exported_paths.insert(manifest.exported_paths.end(), samples.begin(),
                                           samples.end());
            manifest.exported_paths.insert(manifest.exported_paths.end(), sample_banks.begin(),
                                           sample_banks.end());
            manifest.sample_bank_paths = sample_banks;
            manifest.exported_paths.insert(manifest.exported_paths.end(), wavetables.begin(),
                                           wavetables.end());
            manifest.exported_paths.insert(manifest.exported_paths.end(), licenses.begin(),
                                           licenses.end());
            validate_export_paths(presets, issues);
            validate_export_paths(themes, issues);
            validate_export_paths(samples, issues);
            validate_export_paths(sample_banks, issues);
            validate_export_paths(wavetables, issues);
            validate_export_paths(licenses, issues);
            validate_export_paths_exist(manifest.root, presets, issues);
            validate_export_paths_exist(manifest.root, themes, issues);
            validate_export_paths_exist(manifest.root, samples, issues);
            validate_export_paths_exist(manifest.root, sample_banks, issues);
            validate_export_paths_exist(manifest.root, wavetables, issues);
            validate_export_paths_exist(manifest.root, licenses, issues);
            append_files_under(manifest.root, presets, manifest.pack.presets);
            append_files_under(manifest.root, themes, manifest.pack.themes);
            append_files_under(manifest.root, samples, manifest.pack.samples);
            append_files_under(manifest.root, sample_banks, manifest.pack.sample_banks);
            if (validate_directory_sample_banks)
                validate_sample_banks(manifest.root, sample_banks, &manifest.exported_paths,
                                      issues);
            append_files_under(manifest.root, wavetables, manifest.pack.wavetables);
            manifest.pack.presets = preset_files(manifest.pack.presets);
            if (!presets.empty())
                manifest.exported_kind_names.emplace_back("presets");
            if (!themes.empty())
                manifest.exported_kind_names.emplace_back("themes");
            if (!samples.empty())
                manifest.exported_kind_names.emplace_back("samples");
            if (!sample_banks.empty())
                manifest.exported_kind_names.emplace_back("sample-banks");
            if (!wavetables.empty())
                manifest.exported_kind_names.emplace_back("wavetables");
        } else if (exports.isObject()) {
            const auto presets = string_array_member(exports, "presets");
            const auto themes = string_array_member(exports, "themes");
            const auto samples = string_array_member(exports, "samples");
            const auto sample_banks = string_array_member(exports, "sampleBanks");
            const auto wavetables = string_array_member(exports, "wavetables");
            const auto licenses = string_array_member(exports, "licenses");
            manifest.exported_paths.insert(manifest.exported_paths.end(), presets.begin(),
                                           presets.end());
            manifest.exported_paths.insert(manifest.exported_paths.end(), themes.begin(),
                                           themes.end());
            manifest.exported_paths.insert(manifest.exported_paths.end(), samples.begin(),
                                           samples.end());
            manifest.exported_paths.insert(manifest.exported_paths.end(), sample_banks.begin(),
                                           sample_banks.end());
            manifest.sample_bank_paths = sample_banks;
            manifest.exported_paths.insert(manifest.exported_paths.end(), wavetables.begin(),
                                           wavetables.end());
            manifest.exported_paths.insert(manifest.exported_paths.end(), licenses.begin(),
                                           licenses.end());
            if (!presets.empty())
                manifest.exported_kind_names.emplace_back("presets");
            if (!themes.empty())
                manifest.exported_kind_names.emplace_back("themes");
            if (!samples.empty())
                manifest.exported_kind_names.emplace_back("samples");
            if (!sample_banks.empty())
                manifest.exported_kind_names.emplace_back("sample-banks");
            if (!wavetables.empty())
                manifest.exported_kind_names.emplace_back("wavetables");
            validate_export_paths(presets, issues);
            validate_export_paths(themes, issues);
            validate_export_paths(samples, issues);
            validate_export_paths(sample_banks, issues);
            validate_export_paths(wavetables, issues);
            validate_export_paths(licenses, issues);
        }

        if (manifest.archive)
            validate_archive_entries(input, issues, &manifest.exported_paths, limits);
        // With `extract_into` (an install's private stage) the payload is
        // extracted there and kept, so the sample banks checked are the bytes
        // installed; otherwise a temporary extraction serves the check alone.
        if (manifest.archive && extract_into && issues.empty()) {
            run_content_copy_after_scan_for_testing();
            std::string extract_error;
            if (!extract_archive_content(input, *extract_into, extract_error, limits))
                issues.push_back("archive-extract: " + extract_error);
            else if (validate_archive_sample_banks && !manifest.sample_bank_paths.empty())
                validate_sample_banks(*extract_into, manifest.sample_bank_paths, nullptr, issues);
        } else if (manifest.archive && validate_archive_sample_banks && issues.empty() &&
                   !manifest.sample_bank_paths.empty()) {
            const auto temporary_root = temporary_content_validation_root();
            std::string extract_error;
            if (!extract_archive_content(input, temporary_root, extract_error, limits)) {
                issues.push_back("sample-bank: " + extract_error);
            } else {
                validate_sample_banks(temporary_root, manifest.sample_bank_paths, nullptr, issues);
            }
            std::error_code remove_error;
            fs::remove_all(temporary_root, remove_error);
        }
    } catch (const std::exception& e) {
        issues.push_back(std::string("invalid-json: ") + e.what());
        return std::nullopt;
    } catch (...) {
        issues.push_back("invalid-json");
        return std::nullopt;
    }

    if (!issues.empty())
        return std::nullopt;
    return manifest;
}

std::vector<ContentPackInfo> sorted_packs(std::vector<ContentPackInfo> packs) {
    std::sort(packs.begin(), packs.end(), [](const auto& a, const auto& b) {
        if (a.id != b.id)
            return a.id < b.id;
        return a.version < b.version;
    });
    return packs;
}

bool matches_manifest(const ContentPackInfo& pack, const ContentCapabilityManifest& manifest) {
    if (!manifest.content_kinds.empty()) {
        if (!intersects(exported_kinds(pack), manifest.content_kinds))
            return false;
    }

    if (manifest.capabilities.empty())
        return true;
    return intersects(pack.capabilities, manifest.capabilities);
}

ContentReloadPolicy reload_policy_for_kind(const ContentCapabilityManifest& manifest,
                                           const std::string& kind) {
    if (contains(manifest.hot_reload_kinds, kind))
        return ContentReloadPolicy::hot_reload;
    if (contains(manifest.manual_rescan_kinds, kind))
        return ContentReloadPolicy::manual_rescan;
    return ContentReloadPolicy::restart_required;
}

std::vector<LocalContentManifest> installed_content(const fs::path& data_root) {
    std::vector<LocalContentManifest> entries;
    std::error_code ec;
    const auto root = ContentRegistry::content_root_for_data_root(data_root);
    if (!fs::exists(root, ec))
        return entries;

    for (fs::directory_iterator plugins(root, ec), plugins_end; !ec && plugins != plugins_end;
         plugins.increment(ec)) {
        if (!plugins->is_directory(ec) || is_reserved_content_entry(plugins->path()))
            continue;
        for (fs::directory_iterator ids(plugins->path(), ec), ids_end; !ec && ids != ids_end;
             ids.increment(ec)) {
            if (!ids->is_directory(ec) || is_reserved_content_entry(ids->path()))
                continue;
            for (fs::directory_iterator versions(ids->path(), ec), versions_end;
                 !ec && versions != versions_end; versions.increment(ec)) {
                if (!versions->is_directory(ec))
                    continue;
                if (is_reserved_content_entry(versions->path()))
                    continue;
                std::vector<std::string> issues;
                // Inventory only: never hash the installed library here, and
                // never let a bank issue erase an installed pack's presets and
                // themes from the index. Verification belongs to validate,
                // preview, and install.
                if (auto manifest =
                        load_local_content_manifest(versions->path(), issues, false, false)) {
                    manifest->root = versions->path();
                    manifest->pack.root = versions->path();
                    entries.push_back(std::move(*manifest));
                }
            }
        }
    }

    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        if (a.pack.id != b.pack.id)
            return a.pack.id < b.pack.id;
        return a.pack.version < b.pack.version;
    });
    return entries;
}

bool write_content_index(const fs::path& data_root) {
    const auto entries = installed_content(data_root);
    std::string out = "{\n  \"version\": 1,\n  \"updated_at\": " + json_string(now_string()) +
                      ",\n  \"content\": [";
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& entry = entries[i];
        const auto rel = fs::relative(entry.root, data_root).generic_string();
        std::string plugin_id;
        const auto rel_path =
            fs::relative(entry.root, ContentRegistry::content_root_for_data_root(data_root));
        auto it = rel_path.begin();
        if (it != rel_path.end())
            plugin_id = it->string();

        out += i == 0 ? "\n" : ",\n";
        out += "    {\"id\":" + json_string(entry.pack.id) +
               ",\"version\":" + json_string(entry.pack.version) +
               ",\"plugin_id\":" + json_string(plugin_id) + ",\"root\":" + json_string(rel) +
               ",\"manifest_sha256\":" + json_string(entry.manifest_sha256) +
               ",\"kind\":" + strings_json(entry.pack.kinds) +
               ",\"capabilities\":" + strings_json(entry.pack.capabilities) + "}";
    }
    out += entries.empty() ? "\n  ]\n}\n" : "\n  ]\n}\n";
    return write_text(ContentRegistry::content_root_for_data_root(data_root) / "index.json", out);
}

} // namespace

ContentRegistry::ContentRegistry(fs::path data_root) : data_root_(std::move(data_root)) {}

fs::path ContentRegistry::platform_data_root() {
    if (auto override = runtime::get_env("PULP_USER_DATA_DIR"); override && !override->empty())
        return fs::path(*override);
    if (auto base = pulp::platform::special_dir(pulp::platform::SpecialDir::app_data);
        !base.empty()) {
#if defined(_WIN32) || defined(__APPLE__)
        return base / "Pulp";
#else
        return base / "pulp";
#endif
    }
    return fs::current_path() / ".pulp-user-data";
}

fs::path ContentRegistry::content_root_for_data_root(const fs::path& data_root) {
    return data_root / "Content";
}

fs::path ContentRegistry::content_root() const {
    return content_root_for_data_root(data_root_);
}

std::vector<ContentPackInfo> ContentRegistry::packs_for_plugin(const std::string& plugin_id) const {
    std::vector<ContentPackInfo> packs;
    // The id names one directory under the Content root: an id that is not a
    // safe path component, or one in the installer's reserved namespace (a
    // stage or an update backup, in any letter case), names no plug-in.
    if (!safe_id_component(plugin_id))
        return packs;
    const auto plugin_root = content_root() / plugin_id;
    std::error_code ec;
    if (!fs::is_directory(plugin_root, ec))
        return packs;

    for (fs::directory_iterator package_it(plugin_root, ec), package_end;
         !ec && package_it != package_end; package_it.increment(ec)) {
        if (!package_it->is_directory(ec) || is_reserved_content_entry(package_it->path()))
            continue;
        for (fs::directory_iterator version_it(package_it->path(), ec), version_end;
             !ec && version_it != version_end; version_it.increment(ec)) {
            if (!version_it->is_directory(ec))
                continue;
            if (is_reserved_content_entry(version_it->path()))
                continue;
            if (auto pack = load_pack(version_it->path()))
                packs.push_back(std::move(*pack));
        }
    }

    return sorted_packs(std::move(packs));
}

std::vector<ContentPackInfo>
ContentRegistry::packs_for_plugin(const ContentCapabilityManifest& manifest) const {
    auto packs = packs_for_plugin(manifest.plugin_id);
    packs.erase(std::remove_if(packs.begin(), packs.end(),
                               [&](const auto& pack) { return !matches_manifest(pack, manifest); }),
                packs.end());
    return packs;
}

std::vector<PresetInfo>
ContentRegistry::presets_for_plugin(const ContentCapabilityManifest& manifest) const {
    std::vector<PresetInfo> presets;
    if (!contains(manifest.content_kinds, "presets") ||
        !contains(manifest.capabilities, "content.presets.v1")) {
        return presets;
    }
    for (const auto& pack : packs_for_plugin(manifest)) {
        for (const auto& path : pack.presets) {
            PresetInfo info;
            info.name = path.stem().string();
            info.path = path;
            info.is_factory = true;
            info.folder = pack.name.empty() ? pack.id : pack.name;
            info.tags = pack.capabilities;
            presets.push_back(std::move(info));
        }
    }

    std::sort(presets.begin(), presets.end(), [](const auto& a, const auto& b) {
        if (a.name != b.name)
            return a.name < b.name;
        return a.path.string() < b.path.string();
    });
    return presets;
}

const char* to_string(ContentReloadPolicy policy) {
    switch (policy) {
    case ContentReloadPolicy::hot_reload:
        return "hot-reload";
    case ContentReloadPolicy::manual_rescan:
        return "manual-rescan";
    case ContentReloadPolicy::restart_required:
        return "restart-required";
    }
    return "restart-required";
}

namespace {
// The preview, optionally extracting an archive into `extract_into` (an
// install's private stage) for its checks; see load_local_content_manifest.
ContentInstallPreview preview_install(const fs::path& input,
                                      const ContentCapabilityManifest& plugin,
                                      const fs::path& data_root, const ContentInstallLimits& limits,
                                      const fs::path* extract_into) {
    ContentInstallPreview preview;
    preview.source = input;
    preview.plugin = plugin;
    if (!safe_id_component(plugin.plugin_id)) {
        preview.issues.push_back("invalid-plugin-id: plugin id is not a safe path component");
        return preview;
    }

    std::vector<std::string> issues;
    run_content_preview_read_for_testing();
    auto local = load_local_content_manifest(input, issues, true, true, limits, extract_into);
    if (!local) {
        preview.issues = std::move(issues);
        return preview;
    }

    preview.pack = std::move(local->pack);
    preview.install_root = ContentRegistry::content_root_for_data_root(data_root) /
                           plugin.plugin_id / preview.pack.id / preview.pack.version;

    auto kinds = local->exported_kind_names;
    if (kinds.empty())
        kinds = exported_kinds(preview.pack);
    if (!intersects(kinds, plugin.content_kinds)) {
        issues.push_back("content-kind-mismatch: pack exports " + strings_json(kinds) +
                         " but plugin accepts " + strings_json(plugin.content_kinds));
    }
    if (!preview.pack.capabilities.empty() &&
        !intersects(preview.pack.capabilities, plugin.capabilities)) {
        issues.push_back(
            "capability-mismatch: pack capabilities do not match plugin runtime capabilities");
    }

    for (const auto& kind : kinds) {
        if (!contains(plugin.content_kinds, kind))
            continue;
        preview.policies.push_back(
            ContentInstallPolicy{kind, reload_policy_for_kind(plugin, kind)});
    }

    preview.issues = std::move(issues);
    preview.ok = preview.issues.empty();
    return preview;
}
} // namespace

ContentInstallPreview preview_content_pack_install(const fs::path& input,
                                                   const ContentCapabilityManifest& plugin,
                                                   const fs::path& data_root,
                                                   const ContentInstallLimits& limits) {
    return preview_install(input, plugin, data_root, limits, nullptr);
}

namespace {

// The export paths a staged manifest declares, and its sample banks, read
// before the exports are copied (so nothing yet checks that they exist).
bool declared_content_exports(const fs::path& staged_manifest, std::vector<std::string>& declared,
                              std::vector<std::string>& bank_paths, std::string& error) {
    try {
        const auto json = choc::json::parse(read_text(staged_manifest));
        const auto exports = json["exports"];
        if (!exports.isObject())
            return true;
        for (const char* key :
             {"presets", "themes", "samples", "sampleBanks", "wavetables", "licenses"}) {
            const auto paths = string_array_member(exports, key);
            declared.insert(declared.end(), paths.begin(), paths.end());
        }
        bank_paths = string_array_member(exports, "sampleBanks");
        return true;
    } catch (const std::exception& e) {
        error = std::string("invalid-json: ") + e.what();
    } catch (...) {
        error = "invalid-json";
    }
    return false;
}

} // namespace

ContentInstallResult install_content_pack(const fs::path& input,
                                          const ContentCapabilityManifest& plugin,
                                          const fs::path& data_root, bool approved,
                                          const ContentInstallLimits& limits) {
    ContentInstallResult result;
    // An unapproved request only inspects: the public preview reports what an
    // install would do, and nothing is staged or written.
    if (!approved) {
        result.preview = preview_content_pack_install(input, plugin, data_root, limits);
        result.issues = result.preview.issues;
        if (result.preview.ok)
            result.issues.push_back(
                "approval-required: content install requires explicit approval");
        return result;
    }

    // The input is opened once and classified by what was opened; every later
    // read goes through that descriptor, never the pathname. An archive is
    // snapshotted from it and only the snapshot is checked and extracted, in
    // the stage. A directory pack's manifest and exports (bank-referenced
    // audio included) are copied beneath its opened root into the stage, and
    // the install decision is taken from that staged copy alone. So a path
    // that becomes an archive, or a root replaced by another, after open
    // changes nothing that is checked or installed.
    using Kind = ContentSource::Kind;
    std::string error;
    ContentSource source;
    if (!source.open(input, error)) {
        result.issues.push_back(error);
        return result;
    }
    // A refusal is decided from the pinned classification alone: the original
    // pathname is never read again, so nothing that appears there after open
    // is inspected or extracted.
    result.preview.source = input;
    result.preview.plugin = plugin;
    if (!safe_id_component(plugin.plugin_id)) {
        result.issues.push_back("invalid-plugin-id: plugin id is not a safe path component");
        return result;
    }
    if (source.kind() == Kind::missing) {
        result.issues.push_back("missing-input: content pack `" + input.string() +
                                "` does not exist");
        return result;
    }
    if (source.kind() == Kind::other) {
        result.issues.push_back("input-kind: content install requires a content-pack "
                                "directory or .pulpcontent archive, not a bare manifest "
                                "file, and the input must not change kind");
        return result;
    }

    ContentStage stage;
    const auto plugin_root =
        ContentRegistry::content_root_for_data_root(data_root) / plugin.plugin_id;
    if (!stage.create(plugin_root, error)) {
        result.issues.push_back(error);
        return result;
    }
    run_content_input_checked_for_testing();
    const auto pack_dir = stage.pack_dir();
    if (source.kind() == Kind::archive) {
        const auto snapshot = stage.snapshot_path(input);
        if (!source.snapshot_to(snapshot, error)) {
            result.issues.push_back(error);
            return result;
        }
        result.preview = preview_install(snapshot, plugin, data_root, limits, &pack_dir);
    } else {
        std::vector<std::string> bank_paths;
        const auto declared = [&](const fs::path& staged_manifest, std::vector<std::string>& out,
                                  std::string& why) {
            return declared_content_exports(staged_manifest, out, bank_paths, why);
        };
        if (!source.copy_pack_to(pack_dir, declared, error)) {
            result.issues.push_back(error);
            return result;
        }
        // Audio a sample bank references outside the declared exports.
        std::vector<std::string> bank_audio;
        std::error_code ec;
        for (const auto& sample : referenced_bank_samples(pack_dir, bank_paths)) {
            if (!fs::exists(fs::symlink_status(pack_dir / sample, ec)) &&
                std::find(bank_audio.begin(), bank_audio.end(), sample) == bank_audio.end())
                bank_audio.push_back(sample);
        }
        if (!bank_audio.empty() && !source.copy_paths_to(pack_dir, bank_audio, error)) {
            result.issues.push_back(error);
            return result;
        }
        result.preview = preview_install(pack_dir, plugin, data_root, limits, nullptr);
    }
    result.preview.source = input;
    result.issues = result.preview.issues;
    if (!result.preview.ok)
        return result;
    std::error_code exists_ec;
    if (fs::exists(result.preview.install_root, exists_ec)) {
        result.issues.push_back("already-installed: content pack already installed; use an "
                                "explicit update flow to replace it");
        return result;
    }

    if (!stage.publish(result.preview.install_root, error)) {
        result.issues.push_back(error);
        return result;
    }
    // Describe the pack where it now lives: the stage it was built in is gone
    // once this returns, and an archive preview carries no file paths at all.
    {
        std::vector<std::string> ignored;
        if (auto published = load_local_content_manifest(result.preview.install_root, ignored,
                                                         false, false, limits))
            result.preview.pack = std::move(published->pack);
    }
    if (content_index_write_fault_for_testing() || !write_content_index(data_root)) {
        // Remove the version this install published; the stage removes the
        // package directories it created once they are empty again.
        std::error_code remove_ec;
        fs::remove_all(result.preview.install_root, remove_ec);
        result.issues.push_back("index-write: failed to write content index");
        return result;
    }

    result.ok = true;
    return result;
}

std::vector<std::string> referenced_bank_samples(const fs::path& staged_root,
                                                 const std::vector<std::string>& bank_paths) {
    std::vector<std::string> samples;
    const auto is_bank = [](const fs::path& path) {
        const auto name = path.filename().string();
        const auto ends = [&](std::string_view suffix) {
            return name.size() > suffix.size() &&
                   std::string_view(name).substr(name.size() - suffix.size()) == suffix;
        };
        return ends(".bank") || ends(".bank.json");
    };
    std::vector<fs::path> banks;
    std::error_code ec;
    for (const auto& exported : bank_paths) {
        if (!pulp::runtime::is_safe_relative_path(fs::path(exported)))
            continue;
        const auto path = staged_root / exported;
        if (fs::is_symlink(fs::symlink_status(path, ec)))
            continue;
        if (fs::is_directory(path, ec)) {
            for (fs::recursive_directory_iterator it(path, ec), end; !ec && it != end;
                 it.increment(ec)) {
                if (!it->is_symlink(ec) && it->is_regular_file(ec) && is_bank(it->path()))
                    banks.push_back(it->path());
            }
            ec.clear();
        } else if (fs::is_regular_file(path, ec)) {
            banks.push_back(path);
        }
    }
    for (const auto& bank : banks) {
        std::ifstream in(bank, std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(in),
                               std::istreambuf_iterator<char>()};
        const auto parsed = pulp::audio::parse_sample_bank_json(text);
        if (!parsed.valid())
            continue;
        for (const auto& sample : parsed.manifest.samples) {
            if (std::find(samples.begin(), samples.end(), sample.path) == samples.end())
                samples.push_back(sample.path);
        }
    }
    return samples;
}

ContentPresetSource content_registry_preset_source() {
    return [](const ContentCapabilityManifest& manifest, const fs::path& data_root) {
        ContentRegistry registry(data_root.empty() ? ContentRegistry::platform_data_root()
                                                   : data_root);
        return registry.presets_for_plugin(manifest);
    };
}

} // namespace pulp::state
