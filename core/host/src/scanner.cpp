// Plugin Scanner implementation
// Scans standard system directories for plugin bundles.
// Each format has platform-specific default paths.

#include <pulp/host/detail/plugin_path.hpp>
#include <pulp/host/scanner.hpp>
#include <pulp/host/isolated_scanner.hpp>
#include <pulp/host/scan_blacklist.hpp>
#include <pulp/host/scan_cache.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/runtime/system.hpp>
#include <filesystem>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <optional>
#include <regex>
#include <string>

namespace fs = std::filesystem;

namespace pulp::host {

namespace {

// Parse the plugin URI out of an LV2 bundle's manifest.ttl so we can set
// PluginInfo::unique_id to the stable LV2 URI instead of the directory
// name. The URI is what `plugin_slot_lv2.cpp` keys against when selecting
// a descriptor at load time, and it's what graph_serializer rehydration
// uses to re-find the plugin across sessions (filenames collide; URIs
// don't).
//
// We only support the common manifest.ttl shape:
//   <URI> a lv2:Plugin ;  ...
// This matches LV2's canonical manifest pattern. If we can't find a URI
// stanza we fall back to the previous behavior (directory stem) so the
// scanner stays best-effort.
std::string parse_lv2_plugin_uri(const std::string& bundle_dir) {
    std::error_code ec;
    auto manifest = detail::plugin_path_from_utf8(bundle_dir) / "manifest.ttl";
    if (!fs::exists(manifest, ec)) return {};

    std::ifstream f(manifest);
    if (!f) return {};
    std::string content((std::istreambuf_iterator<char>(f)),
                        std::istreambuf_iterator<char>());

    // Match only subject-position `<URI>` tokens. A single broad regex can
    // accidentally capture an object URI from predicates such as
    // `rdfs:seeAlso <plugin.ttl> ; a lv2:Plugin`, which is not the plugin ID.
    const std::regex type_re(
        R"((^|[;\s])a\s+(?:[A-Za-z_][\w-]*:[A-Za-z_][\w-]*\s*,\s*)*lv2:Plugin)",
        std::regex::ECMAScript);
    std::size_t pos = 0;
    while ((pos = content.find('<', pos)) != std::string::npos) {
        const auto line_start = content.rfind('\n', pos);
        const auto token_start = line_start == std::string::npos ? 0 : line_start + 1;
        bool first_token_on_line = true;
        for (std::size_t i = token_start; i < pos; ++i) {
            if (!std::isspace(static_cast<unsigned char>(content[i]))) {
                first_token_on_line = false;
                break;
            }
        }
        if (!first_token_on_line) {
            ++pos;
            continue;
        }

        const auto uri_end = content.find('>', pos + 1);
        if (uri_end == std::string::npos) break;

        const auto next_line = content.find('\n', uri_end + 1);
        auto statement_end = std::string::npos;
        std::size_t scan_line = next_line;
        while (scan_line != std::string::npos) {
            const auto next_token = content.find_first_not_of(" \t\r\n", scan_line);
            if (next_token == std::string::npos) break;
            if (content[next_token] == '<') {
                statement_end = next_token;
                break;
            }
            scan_line = content.find('\n', next_token);
        }
        const auto body_begin = uri_end + 1;
        const auto body_len = statement_end == std::string::npos
                            ? std::string::npos
                            : statement_end - body_begin;
        const auto body = content.substr(body_begin, body_len);
        if (std::regex_search(body, type_re)) {
            return content.substr(pos + 1, uri_end - pos - 1);
        }
        pos = uri_end + 1;
    }
    return {};
}

}  // namespace

// Forward-declared in scanner_vst3.cpp. Reads
// Contents/Resources/moduleinfo.json and returns the first audio-effect
// class's CID normalized to a 32-char lowercase hex string. Returns
// empty string when moduleinfo.json is missing or unparseable — the
// scanner then falls back to the directory stem. No dlopen, no
// bundleEntry: safe to call across an entire plugin folder.
std::string read_vst3_bundle_fuid(const std::string& path);

std::vector<std::string> PluginScanner::default_paths(PluginFormat format) {
    std::vector<std::string> paths;

#ifdef __APPLE__
    auto home = runtime::get_env("HOME");
    std::string home_str = home.value_or("");

    switch (format) {
        case PluginFormat::VST3:
            paths.push_back(home_str + "/Library/Audio/Plug-Ins/VST3");
            paths.push_back("/Library/Audio/Plug-Ins/VST3");
            break;
        case PluginFormat::AudioUnit:
        case PluginFormat::AudioUnitV3:
            paths.push_back(home_str + "/Library/Audio/Plug-Ins/Components");
            paths.push_back("/Library/Audio/Plug-Ins/Components");
            break;
        case PluginFormat::CLAP:
            paths.push_back(home_str + "/Library/Audio/Plug-Ins/CLAP");
            paths.push_back("/Library/Audio/Plug-Ins/CLAP");
            break;
        case PluginFormat::LV2:
            break; // LV2 not typical on macOS
        case PluginFormat::BuiltIn:
            break;
    }
#elif defined(_WIN32)
    // A per-user install needs no administrator rights and goes to the user's
    // own Programs/Common folder.
    const auto local_app_data = runtime::get_env("LOCALAPPDATA");
    switch (format) {
        case PluginFormat::VST3:
            if (local_app_data)
                paths.push_back(*local_app_data + "\\Programs\\Common\\VST3");
            paths.push_back("C:\\Program Files\\Common Files\\VST3");
            break;
        case PluginFormat::CLAP:
            if (local_app_data)
                paths.push_back(*local_app_data + "\\Programs\\Common\\CLAP");
            paths.push_back("C:\\Program Files\\Common Files\\CLAP");
            break;
        default: break;
    }
#elif defined(__linux__)
    auto home = runtime::get_env("HOME");
    std::string home_str = home.value_or("");

    switch (format) {
        case PluginFormat::VST3:
            paths.push_back(home_str + "/.vst3");
            paths.push_back("/usr/lib/vst3");
            paths.push_back("/usr/local/lib/vst3");
            break;
        case PluginFormat::CLAP:
            paths.push_back(home_str + "/.clap");
            paths.push_back("/usr/lib/clap");
            break;
        case PluginFormat::LV2:
            paths.push_back(home_str + "/.lv2");
            paths.push_back("/usr/lib/lv2");
            paths.push_back("/usr/local/lib/lv2");
            break;
        default: break;
    }
#endif

    return paths;
}

bool PluginScanner::is_plugin_bundle(const std::string& path, PluginFormat format) {
    switch (format) {
        case PluginFormat::VST3:
            return path.ends_with(".vst3");
        case PluginFormat::AudioUnit:
        case PluginFormat::AudioUnitV3:
            return path.ends_with(".component");
        case PluginFormat::CLAP:
            return path.ends_with(".clap");
        case PluginFormat::LV2:
            return path.ends_with(".lv2");
        case PluginFormat::BuiltIn:
            return false;
    }
    return false;
}

PluginInfo PluginScanner::scan_vst3_bundle(const std::string& path) {
    PluginInfo info;
    info.path = path;
    info.format = PluginFormat::VST3;
    info.name = detail::plugin_path_to_utf8(detail::plugin_path_from_utf8(path).stem());

    // Prefer the real VST3 FUID (`PClassInfo::cid`) over the display name so
    // graph_serializer rehydration keys against a stable 32-char plugin
    // identity. Two plugins that happen to share a display name (e.g.
    // "Compressor.vst3") would otherwise collide when the graph serializes
    // and reloads across sessions. We read the CID from
    // Contents/Resources/moduleinfo.json — Steinberg's declarative bundle
    // metadata — so we never dlopen the plugin at scan time.
    std::string fuid = read_vst3_bundle_fuid(path);
    if (!fuid.empty()) {
        info.unique_id = std::move(fuid);
        return info;
    }
    // Fallback: bundle doesn't ship moduleinfo.json. Keep the old
    // stem-based identifier so rehydration remains best-effort.
    info.unique_id = info.name;
    return info;
}

// Forward-declared in scanner_clap.cpp when CLAP SDK is available; returns
// all descriptors in a bundle (one .clap file may host multiple plugins).
#if PULP_HOST_HAS_CLAP
std::vector<PluginInfo> scan_clap_bundle_descriptors(const std::string& path);
#endif

PluginInfo PluginScanner::scan_clap_bundle(const std::string& path) {
    // Single-entry stub retained for callers that expect one PluginInfo per
    // bundle. Real multi-plugin enumeration happens in scan_directory via
    // scan_clap_bundle_descriptors.
    PluginInfo info;
    info.path = path;
    info.format = PluginFormat::CLAP;
    info.name = detail::plugin_path_to_utf8(detail::plugin_path_from_utf8(path).stem());
    info.unique_id = info.name;
    return info;
}

PluginInfo PluginScanner::scan_lv2_bundle(const std::string& path) {
    PluginInfo info;
    info.path = path;
    info.format = PluginFormat::LV2;
    info.name = detail::plugin_path_to_utf8(detail::plugin_path_from_utf8(path).stem());

    // Prefer the plugin URI from manifest.ttl. The URI is what
    // plugin_slot_lv2.cpp uses at load time to select the correct descriptor,
    // and what graph_serializer rehydration matches against across sessions.
    // Falls back to the directory stem on parse failure so the scanner stays
    // best-effort.
    std::string uri = parse_lv2_plugin_uri(path);
    if (!uri.empty()) {
        info.unique_id = std::move(uri);
    } else {
        info.unique_id = info.name;
    }
    return info;
}

std::vector<PluginInfo> PluginScanner::scan_bundle(const std::string& path, PluginFormat format) {
    std::vector<PluginInfo> results;
    // is_plugin_bundle judges the name alone; a path that is not on disk has
    // no descriptors, and the VST3/LV2 metadata scanners would otherwise
    // invent one from the file name.
    std::error_code ec;
    if (!is_plugin_bundle(path, format) || !fs::exists(detail::plugin_path_from_utf8(path), ec))
        return results;
    PluginScanner scanner;
    switch (format) {
    case PluginFormat::VST3:
        results.push_back(scanner.scan_vst3_bundle(path));
        break;
    case PluginFormat::CLAP: {
#if PULP_HOST_HAS_CLAP
        results = scan_clap_bundle_descriptors(path);
#else
        results.push_back(scanner.scan_clap_bundle(path));
#endif
        break;
    }
    case PluginFormat::LV2:
        results.push_back(scanner.scan_lv2_bundle(path));
        break;
    case PluginFormat::AudioUnit:
    case PluginFormat::AudioUnitV3:
    case PluginFormat::BuiltIn:
        break;
    }
    return results;
}

std::vector<PluginInfo> PluginScanner::scan_directory(const std::string& dir, PluginFormat format,
                                                      const ScanOptions& options,
                                                      const IsolatedPluginScanner* isolated) {
    std::vector<PluginInfo> results;

    if (format == PluginFormat::BuiltIn) return results;
    // Without a worker, a CLAP entry point runs here; only a caller who asked
    // for that gets it. With a cache the walk still serves cached bundles.
    const bool clap_cache_only =
        format == PluginFormat::CLAP && !isolated && !options.in_process_clap;
    if (clap_cache_only && !options.scan_cache)
        return results;

    std::error_code ec;
    const auto directory = detail::plugin_path_from_utf8(dir);
    if (!fs::is_directory(directory, ec))
        return results;

    for (const auto& entry : fs::directory_iterator(directory, ec)) {
        auto path = detail::plugin_path_to_utf8(entry.path());
        if (!is_plugin_bundle(path, format)) continue;

        // Consult the blacklist before opening the bundle so an entry that
        // crashed a previous scan is never dlopen'd again.
        if (options.blacklist && options.blacklist->is_blacklisted(path))
            continue;

        if (format == PluginFormat::CLAP && options.scan_cache) {
            // An unchanged bundle's earlier verdict stands; nothing is run for
            // it. Only bundles enumerated to one descriptor are cached, so a
            // hit is the whole answer.
            if (auto cached = options.scan_cache->get(path)) {
                results.push_back(std::move(*cached));
                continue;
            }
            if (clap_cache_only)
                continue;
        }

        if (format == PluginFormat::CLAP && isolated) {
            // The bundle's entry point runs in the worker; this process only
            // reads the descriptors it printed. A crash or hang is the
            // bundle's verdict, recorded so the next scan never opens it.
            auto outcome = isolated->scan(path, options.scan_worker_timeout_ms);
            switch (outcome.status) {
            case ScanStatus::Ok:
                results.insert(results.end(), outcome.descriptors.begin(),
                               outcome.descriptors.end());
                if (options.scan_cache && outcome.descriptors.size() == 1)
                    options.scan_cache->put(path, outcome.descriptors.front());
                break;
            case ScanStatus::Crash:
            case ScanStatus::Timeout:
                runtime::log_warn("CLAP scan: '{}' crashed its scan worker: {}", path,
                                  outcome.error_message);
                if (options.blacklist)
                    options.blacklist->blacklist(path, outcome.error_message);
                break;
            case ScanStatus::NotPlugin:
                break;
            case ScanStatus::FormatError:
            case ScanStatus::WorkerMissing:
            case ScanStatus::ProtocolError:
                // The worker, not the bundle, failed: no verdict, no
                // blacklist entry.
                runtime::log_warn("CLAP scan: worker could not scan '{}': {}", path,
                                  outcome.error_message);
                break;
            }
            continue;
        }

        auto found = scan_bundle(path, format);
        if (format == PluginFormat::CLAP && options.scan_cache && found.size() == 1)
            options.scan_cache->put(path, found.front());
        results.insert(results.end(), found.begin(), found.end());
    }

    return results;
}

#ifdef __APPLE__
// Implemented in scanner_au.mm using AudioComponent APIs (the supported
// discovery mechanism — also handles AUv3 app extensions).
std::vector<PluginInfo> scan_audio_units_api();

std::vector<PluginInfo> PluginScanner::scan_audio_units() {
    return scan_audio_units_api();
}
#endif

std::vector<PluginInfo> PluginScanner::scan(const ScanOptions& options) {
    return scan_report(options).plugins;
}

ScanReport PluginScanner::scan_report(const ScanOptions& options) {
    ScanReport report;
    auto& all = report.plugins;
    int total_dirs = 0;
    int scanned = 0;

    // CLAP enumeration executes each bundle, so it runs in a disposable
    // worker unless the caller asked for this process. Resolve the worker
    // once per scan. Without one, and without that explicit ask, CLAP is
    // skipped: enumerating anyway would run every installed bundle's entry
    // point inside whatever process this is, which may be a DAW.
    std::optional<IsolatedPluginScanner> isolated;
    bool scan_clap = options.scan_clap;
    if (options.scan_clap && !options.in_process_clap) {
        const auto worker = find_scan_worker(options.scan_worker_path);
        if (!worker.empty()) {
            isolated.emplace(worker);
        } else {
            // A cache still answers for bundles it already knows; the
            // directory walk below serves those and nothing else.
            scan_clap = options.scan_cache != nullptr;
            report.clap_skipped_no_worker = true;
            report.error =
                "no scan worker found" +
                (options.scan_worker_path.empty()
                     ? std::string(" (PULP_SCAN_WORKER unset; no pulp-scan-worker beside the "
                                   "executable)")
                     : " at '" + options.scan_worker_path + "'") +
                "; CLAP bundles were not enumerated. Set ScanOptions::in_process_clap "
                "(pulp scan --in-process) to run their entry points in this process.";
            runtime::log_error("PluginScanner: {}", report.error);
        }
    }

    auto scan_format = [&](PluginFormat fmt) {
        // Hermetic lanes can supply explicit scan roots without also walking
        // the machine's installed plugin collection.
        std::vector<std::string> paths;
        if (!options.only_extra_paths) {
            paths = default_paths(fmt);
        }
        for (auto& extra : options.extra_paths) paths.push_back(extra);

        for (auto& dir : paths) {
            if (options.on_progress) {
                options.on_progress(dir, scanned++, total_dirs);
            }
            // Keep blacklist filtering inside scan_directory so skipped
            // bundles are rejected before any format scanner can open them.
            auto found = scan_directory(dir, fmt, options, isolated ? &*isolated : nullptr);
            all.insert(all.end(), found.begin(), found.end());
        }
    };

    if (options.scan_vst3)  scan_format(PluginFormat::VST3);
    if (scan_clap)
        scan_format(PluginFormat::CLAP);
    if (options.scan_lv2)   scan_format(PluginFormat::LV2);

#ifdef __APPLE__
    // AU enumeration uses CoreAudio's AudioComponentFindNext, which walks
    // the system component registry — `extra_paths` doesn't apply. Honor
    // `only_extra_paths` by skipping AU entirely when the caller wants a
    // hermetic path-list scan.
    if (options.scan_au && !options.only_extra_paths) {
        auto au_plugins = scan_audio_units();
        all.insert(all.end(), au_plugins.begin(), au_plugins.end());
    }
#endif

    // Sort by name
    std::sort(all.begin(), all.end(),
        [](const PluginInfo& a, const PluginInfo& b) { return a.name < b.name; });

    runtime::log_info("PluginScanner: found {} plugins", all.size());
    return report;
}

bool plugin_info_from_au_identity(std::string_view identity, PluginInfo& info) {
    // "TYPE:SUBT:MANU" — three four-byte OSTypes, two separators.
    if (identity.size() != 14 || identity[4] != ':' || identity[9] != ':')
        return false;

    const auto type = identity.substr(0, 4);
    const bool is_instrument = type == "aumu";
    const bool is_generator = type == "augn";
    const bool is_effect = type == "aufx" || type == "aumf";
    if (!is_instrument && !is_generator && !is_effect)
        return false;

    // OSType bytes are otherwise unconstrained, but a separator inside a field
    // means the caller mis-assembled the identity rather than chose an odd code.
    if (identity.find(':', 10) != std::string_view::npos ||
        identity.substr(5, 4).find(':') != std::string_view::npos)
        return false;

    // Build into a fresh descriptor rather than overlaying the caller's. An AU
    // identity is a *complete* descriptor, and callers branch on path.empty()
    // to tell "load by identity" from "load by bundle" — overlaying would let a
    // reused PluginInfo keep a stale path and send them down the wrong branch.
    PluginInfo built;
    built.name = std::string(identity);
    built.unique_id = std::string(identity);
    built.format = PluginFormat::AudioUnit;
    built.is_instrument = is_instrument;
    built.is_effect = is_effect;
    // Instruments and generators are sources: they take no audio input.
    built.num_inputs = (is_instrument || is_generator) ? 0 : 2;
    built.num_outputs = 2;
    built.supports_midi_in = is_instrument;
    info = std::move(built);
    return true;
}

} // namespace pulp::host
