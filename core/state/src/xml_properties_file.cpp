#include <pulp/state/xml_properties_file.hpp>

#include <pulp/runtime/detail/durable_file_replacement.hpp>

#include <pugixml.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <span>
#include <string>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace pulp::state {

namespace {

constexpr std::string_view kRoot = "PROPERTIES";
constexpr std::string_view kValue = "VALUE";
constexpr std::string_view kCrlf = "\r\n";

// Decodes one UTF-8 sequence at `at`; an invalid or truncated sequence yields
// U+FFFD and consumes one byte.
std::uint32_t next_code_point(std::string_view s, std::size_t& at) {
    const auto b0 = static_cast<unsigned char>(s[at]);
    auto fail = [&] {
        ++at;
        return 0xFFFDu;
    };
    if (b0 < 0x80) {
        ++at;
        return b0;
    }
    int extra = 0;
    std::uint32_t cp = 0;
    std::uint32_t min = 0;
    if ((b0 & 0xE0) == 0xC0) {
        extra = 1;
        cp = b0 & 0x1F;
        min = 0x80;
    } else if ((b0 & 0xF0) == 0xE0) {
        extra = 2;
        cp = b0 & 0x0F;
        min = 0x800;
    } else if ((b0 & 0xF8) == 0xF0) {
        extra = 3;
        cp = b0 & 0x07;
        min = 0x10000;
    } else
        return fail();
    if (at + static_cast<std::size_t>(extra) >= s.size())
        return fail();
    for (int i = 1; i <= extra; ++i) {
        const auto b = static_cast<unsigned char>(s[at + static_cast<std::size_t>(i)]);
        if ((b & 0xC0) != 0x80)
            return fail();
        cp = (cp << 6) | (b & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        return fail();
    at += static_cast<std::size_t>(extra) + 1;
    return cp;
}

void append_escaped(std::string& out, std::string_view text) {
    std::size_t at = 0;
    while (at < text.size()) {
        const auto cp = next_code_point(text, at);
        switch (cp) {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        default:
            if (cp == 0) {
                // A NUL cannot be read back (attribute values are
                // NUL-terminated), so it is written as U+FFFD like any other
                // byte the format cannot carry.
                out += "&#65533;";
            } else if (cp >= 0x20 && cp < 0x7F) {
                out += static_cast<char>(cp);
            } else {
                out += "&#";
                out += std::to_string(cp);
                out += ';';
            }
        }
    }
}

bool read_file(const std::filesystem::path& path, std::string& out, bool& exists) {
    std::error_code ec;
    exists = std::filesystem::exists(path, ec);
    if (ec)
        return false;
    if (!exists)
        return true;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !in.bad();
}

// Creates `path` with `bytes`, failing if anything (including a symlink, even a
// dangling one) is already there. Never follows a link at `path`.
bool create_exclusive(const std::filesystem::path& path, std::string_view bytes,
                      bool* already_exists) {
    *already_exists = false;
#ifdef _WIN32
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        *already_exists = GetLastError() == ERROR_FILE_EXISTS ||
                          GetLastError() == ERROR_ALREADY_EXISTS;
        return false;
    }
    bool ok = true;
    std::size_t done = 0;
    while (ok && done < bytes.size()) {
        DWORD wrote = 0;
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - done, 1u << 20));
        ok = WriteFile(file, bytes.data() + done, chunk, &wrote, nullptr) && wrote > 0;
        done += wrote;
    }
    ok = CloseHandle(file) && ok;
#else
    int flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    const int fd = ::open(path.c_str(), flags, 0600);
    if (fd < 0) {
        *already_exists = errno == EEXIST;
        return false;
    }
    bool ok = true;
    std::size_t done = 0;
    while (ok && done < bytes.size()) {
        const ssize_t wrote = ::write(fd, bytes.data() + done, bytes.size() - done);
        if (wrote < 0 && errno == EINTR)
            continue;
        ok = wrote > 0;
        if (ok)
            done += static_cast<std::size_t>(wrote);
    }
    ok = (::close(fd) == 0) && ok;
#endif
    if (!ok) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
    return ok;
}

bool is_regular_file_no_follow(const std::filesystem::path& path) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    return !ec && status.type() == std::filesystem::file_type::regular;
}

// Copies `bytes` to `backup` unless something is already there. The copy is
// written to a sibling created exclusively (never through a link) and published
// with a hard link, which refuses an existing name, so an existing backup, or a
// link planted at the backup name, is never written through or replaced.
bool write_backup_once(const std::filesystem::path& backup, std::string_view bytes) {
    std::error_code ec;
    if (std::filesystem::symlink_status(backup, ec).type() != std::filesystem::file_type::not_found)
        return is_regular_file_no_follow(backup);
    static std::atomic<std::uint64_t> counter{0};
    std::filesystem::path partial;
    bool created = false;
    for (int attempt = 0; attempt < 16 && !created; ++attempt) {
        partial = backup;
        partial += "." + std::to_string(std::random_device{}()) + "-" +
                   std::to_string(counter.fetch_add(1)) + ".partial";
        bool exists = false;
        created = create_exclusive(partial, bytes, &exists);
        if (!created && !exists)
            return false;
    }
    if (!created)
        return false;
    std::filesystem::create_hard_link(partial, backup, ec);
    std::error_code ignored;
    std::filesystem::remove(partial, ignored);
    if (ec) {
        // A filesystem without hard links: create the backup itself, still
        // exclusively, so an existing or planted name is refused.
        bool exists = false;
        if (!create_exclusive(backup, bytes, &exists) && !exists)
            return false;
    }
    return is_regular_file_no_follow(backup);
}

void set_error(XmlPropertiesError* error, XmlPropertiesError::Kind kind, std::string message) {
    if (error) {
        error->kind = kind;
        error->message = std::move(message);
        error->backup_path.clear();
    }
}

} // namespace

XmlPropertiesFile::XmlPropertiesFile(std::filesystem::path path) : path_(std::move(path)) {}

std::filesystem::path XmlPropertiesFile::backup_path_for(const std::filesystem::path& path) {
    auto backup = path;
    backup += ".bak";
    return backup;
}

std::optional<std::vector<XmlPropertiesFile::Entry>>
XmlPropertiesFile::parse(std::string_view bytes, XmlPropertiesError* error) {
    // parse_fragment keeps text at the document level as nodes, so text before
    // the root can be refused (without it pugixml drops that text silently).
    // parse_wconv_attribute is off so a literal tab or line feed in a value
    // reads as itself rather than as a space, and parse_eol is off so a
    // literal carriage return (alone or before a line feed) reads as itself
    // rather than being folded into a line feed.
    constexpr unsigned options = (pugi::parse_default | pugi::parse_fragment) &
                                 ~(pugi::parse_wconv_attribute | pugi::parse_eol);
    pugi::xml_document doc;
    const auto result = doc.load_buffer(bytes.data(), bytes.size(), options, pugi::encoding_utf8);
    if (!result) {
        set_error(error, XmlPropertiesError::Kind::parse,
                  std::string("not well-formed XML at byte ") + std::to_string(result.offset) +
                      ": " + result.description());
        return std::nullopt;
    }
    // Text before the first element is an error. Everything after the first
    // element (another root, text, a comment) is ignored.
    pugi::xml_node root;
    for (auto node : doc.children()) {
        if (node.type() == pugi::node_pcdata || node.type() == pugi::node_cdata) {
            set_error(error, XmlPropertiesError::Kind::parse, "text before the root element");
            return std::nullopt;
        }
        if (node.type() == pugi::node_element) {
            root = node;
            break;
        }
    }
    if (!root || std::string_view(root.name()) != kRoot) {
        set_error(error, XmlPropertiesError::Kind::parse,
                  root ? std::string("root element is <") + root.name() + ">, not <PROPERTIES>"
                       : std::string("no root element"));
        return std::nullopt;
    }
    std::vector<Entry> entries;
    for (auto value : root.children()) {
        if (value.type() != pugi::node_element || std::string_view(value.name()) != kValue)
            continue;
        const auto name = value.attribute("name");
        if (!name)
            continue;
        std::string key = name.value();
        std::string val = value.attribute("val").value();
        bool found = false;
        for (auto& entry : entries) {
            if (entry.first == key) {
                entry.second = std::move(val); // first position, last value
                found = true;
                break;
            }
        }
        if (!found)
            entries.emplace_back(std::move(key), std::move(val));
    }
    return entries;
}

std::string XmlPropertiesFile::serialize(const std::vector<Entry>& entries) {
    std::string out;
    out += "<?xml version=\"1.0\" encoding=\"UTF-8\"?>";
    out += kCrlf;
    out += kCrlf;
    out += "<PROPERTIES>";
    out += kCrlf;
    for (const auto& [name, value] : entries) {
        out += "  <VALUE name=\"";
        append_escaped(out, name);
        out += "\" val=\"";
        append_escaped(out, value);
        out += "\"/>";
        out += kCrlf;
    }
    out += "</PROPERTIES>";
    out += kCrlf;
    return out;
}

std::optional<XmlPropertiesFile> XmlPropertiesFile::load(const std::filesystem::path& path,
                                                         XmlPropertiesError* error) {
    std::string bytes;
    bool exists = false;
    if (!read_file(path, bytes, exists)) {
        set_error(error, XmlPropertiesError::Kind::io, "cannot read " + path.string());
        return std::nullopt;
    }
    XmlPropertiesFile file(path);
    if (!exists)
        return file;
    auto entries = parse(bytes, error);
    if (!entries) {
        const auto backup = backup_path_for(path);
        if (write_backup_once(backup, bytes) && error)
            error->backup_path = backup;
        return std::nullopt;
    }
    file.entries_ = std::move(*entries);
    file.saved_ = file.entries_;
    return file;
}

std::optional<std::string> XmlPropertiesFile::get(std::string_view name) const {
    for (const auto& [key, value] : entries_)
        if (key == name)
            return value;
    return std::nullopt;
}

bool XmlPropertiesFile::contains(std::string_view name) const {
    return get(name).has_value();
}

void XmlPropertiesFile::set(std::string_view name, std::string_view value) {
    for (auto& [key, existing] : entries_) {
        if (key == name) {
            existing = std::string(value);
            return;
        }
    }
    entries_.emplace_back(std::string(name), std::string(value));
}

bool XmlPropertiesFile::remove(std::string_view name) {
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->first == name) {
            entries_.erase(it);
            return true;
        }
    }
    return false;
}

bool XmlPropertiesFile::save(XmlPropertiesError* error, XmlPropertiesDurability durability) {
    if (!dirty())
        return true;
    const auto bytes = serialize(entries_);
    auto replacement = runtime::detail::DurableFileReplacement::create(path_);
    if (!replacement || !replacement->valid()) {
        set_error(error, XmlPropertiesError::Kind::io,
                  "cannot create a temporary file beside " + path_.string());
        return false;
    }
    const auto* data = reinterpret_cast<const std::uint8_t*>(bytes.data());
    if (!replacement->write_all(std::span<const std::uint8_t>(data, bytes.size()))) {
        replacement->cancel();
        set_error(error, XmlPropertiesError::Kind::io, "cannot write " + path_.string());
        return false;
    }
    const auto commit_durability = durability == XmlPropertiesDurability::full
                                       ? runtime::detail::DurableFileDurability::full
                                       : runtime::detail::DurableFileDurability::relaxed;
    if (replacement->commit(commit_durability) ==
        runtime::detail::DurableFileCommitOutcome::NotReplaced) {
        set_error(error, XmlPropertiesError::Kind::io, "cannot replace " + path_.string());
        return false;
    }
    saved_ = entries_;
    return true;
}

} // namespace pulp::state
