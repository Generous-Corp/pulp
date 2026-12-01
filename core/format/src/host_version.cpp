#include <pulp/format/host_version.hpp>
#include <pulp/format/runtime_context.hpp>

#include <atomic>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>

namespace pulp::format {

std::optional<HostVersion> parse_host_version(std::string_view s) {
    // Skip leading non-digit text (e.g., "Pro Tools 2024.6").
    size_t i = 0;
    while (i < s.size() && !std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
    if (i == s.size()) return std::nullopt;

    HostVersion v;
    int* parts[3] = {&v.major, &v.minor, &v.patch};
    int part_idx = 0;

    while (i < s.size() && part_idx < 3) {
        size_t start = i;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        if (start == i) break;
        int value = 0;
        auto [ptr, ec] = std::from_chars(s.data() + start, s.data() + i, value);
        if (ec != std::errc{}) return std::nullopt;
        *parts[part_idx++] = value;
        if (i < s.size() && s[i] == '.') ++i; // skip separator
        else break;
    }
    if (part_idx == 0) return std::nullopt;
    return v;
}

// Platform-specific version detection lives in
// `core/format/src/host_version_<platform>.{mm,cpp}`. The cross-platform
// fallback returns an unknown version — adapters must treat that as
// "version-gated quirks off".
#if !defined(__APPLE__) && !defined(_WIN32)
HostVersion detect_host_version(HostType /*type*/) {
    return {};
}
#endif

bool host_type_uses_version(HostType type) noexcept {
    switch (type) {
    case HostType::Unknown:
    case HostType::Other:
    case HostType::Standalone:
        return false;
    default:
        return true;
    }
}

namespace {

struct ProcessHostIdentity {
    HostInfo info;
    std::string identifier;
};

// One detection per process. The once_flag lives behind a pointer so the test
// seam can replace it; production code never resets it.
struct HostDetectionCache {
    std::once_flag once;
    ProcessHostIdentity identity;
};

std::mutex& host_detection_mutex() {
    static std::mutex m;
    return m;
}

std::shared_ptr<HostDetectionCache>& host_detection_cache() {
    static std::shared_ptr<HostDetectionCache> cache;
    return cache;
}

std::atomic<std::size_t>& host_detection_count() {
    static std::atomic<std::size_t> count{0};
    return count;
}

ProcessHostIdentity process_host_identity() {
    std::shared_ptr<HostDetectionCache> cache;
    {
        std::lock_guard<std::mutex> lock(host_detection_mutex());
        auto& slot = host_detection_cache();
        if (!slot)
            slot = std::make_shared<HostDetectionCache>();
        cache = slot;
    }
    std::call_once(cache->once, [&cache] {
        host_detection_count().fetch_add(1, std::memory_order_relaxed);
        ProcessHostIdentity identity;
        identity.identifier = current_auv3_wrapper_identifier();
        identity.info.type = detect_host_type();
        if (host_type_uses_version(identity.info.type))
            identity.info.version = detect_host_version(identity.info.type);
        cache->identity = std::move(identity);
    });
    return cache->identity;
}

// A name the host reported about itself, classified. Unknown names yield
// nullopt so the caller falls back to process detection.
std::optional<HostInfo> host_from_reported_name(std::string_view name, std::string_view version) {
    if (name.empty())
        return std::nullopt;
    HostInfo info;
    info.type = host_type_from_auv3_wrapper(name);
    if (info.type == HostType::Unknown)
        return std::nullopt;
    if (!host_type_uses_version(info.type))
        return info;
    if (auto parsed = parse_host_version(version)) {
        info.version = *parsed;
        return info;
    }
    const auto process = detect_host_info();
    info.version = process.type == info.type ? process.version : detect_host_version(info.type);
    return info;
}

// PULP_RUNTIME_CONTEXT_LOG=<file> appends one line per resolved context, so a
// run inside a real host (whose stdout may be discarded) can show what each
// wrapper resolved. Unset, it costs one getenv per plug-in instance.
void append_runtime_context_log(const RuntimeContext& context) {
    const char* path = std::getenv("PULP_RUNTIME_CONTEXT_LOG");
    if (path == nullptr || *path == '\0')
        return;
    if (std::FILE* f = std::fopen(path, "a")) {
        std::fprintf(f,
                     "format=%.*s embedding=%.*s host.type=%s host.version=%d.%d.%d "
                     "host_reported_name=\"%s\" host_reported_version=\"%s\"\n",
                     static_cast<int>(wrapper_format_name(context.format).size()),
                     wrapper_format_name(context.format).data(),
                     static_cast<int>(embedding_name(context.embedding).size()),
                     embedding_name(context.embedding).data(),
                     host_type_name(context.host.type).c_str(), context.host.version.major,
                     context.host.version.minor, context.host.version.patch,
                     context.host_reported_name.c_str(), context.host_reported_version.c_str());
        std::fclose(f);
    }
}

} // namespace

HostInfo detect_host_info() {
    return process_host_identity().info;
}

std::string detected_host_identifier() {
    return process_host_identity().identifier;
}

std::size_t host_detection_count_for_test() noexcept {
    return host_detection_count().load(std::memory_order_relaxed);
}

void reset_host_detection_for_test() {
    std::lock_guard<std::mutex> lock(host_detection_mutex());
    host_detection_cache().reset();
    host_detection_count().store(0, std::memory_order_relaxed);
}

std::string_view wrapper_format_name(WrapperFormat format) noexcept {
    switch (format) {
    case WrapperFormat::none:
        return "none";
    case WrapperFormat::standalone:
        return "standalone";
    case WrapperFormat::vst3:
        return "vst3";
    case WrapperFormat::au_v2:
        return "au_v2";
    case WrapperFormat::au_v3:
        return "au_v3";
    case WrapperFormat::clap:
        return "clap";
    case WrapperFormat::aax:
        return "aax";
    case WrapperFormat::lv2:
        return "lv2";
    case WrapperFormat::wam:
        return "wam";
    case WrapperFormat::webclap:
        return "webclap";
    }
    return "none";
}

std::string_view embedding_name(Embedding embedding) noexcept {
    switch (embedding) {
    case Embedding::plugin:
        return "plugin";
    case Embedding::standalone_app:
        return "standalone_app";
    case Embedding::offline_tool:
        return "offline_tool";
    }
    return "plugin";
}

RuntimeContext make_runtime_context(WrapperFormat format, Embedding embedding,
                                    std::string host_reported_name,
                                    std::string host_reported_version) {
    RuntimeContext context;
    context.format = format;
    context.embedding = embedding;
    context.host_reported_name = std::move(host_reported_name);
    context.host_reported_version = std::move(host_reported_version);

    if (embedding == Embedding::standalone_app) {
        context.host.type = HostType::Standalone;
        append_runtime_context_log(context);
        return context;
    }

    if (context.host_reported_name.empty()) {
        if (format == WrapperFormat::au_v3)
            context.host_reported_name = current_auv3_wrapper_identifier();
        else if (format == WrapperFormat::au_v2)
            context.host_reported_name = detected_host_identifier();
    }

    if (auto reported =
            host_from_reported_name(context.host_reported_name, context.host_reported_version)) {
        context.host = *reported;
    } else {
        context.host = detect_host_info();
    }
    append_runtime_context_log(context);
    return context;
}

}  // namespace pulp::format
