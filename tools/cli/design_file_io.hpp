// SPDX-License-Identifier: MIT
//
// File IO and ledger-shape checks behind `pulp design lint-adherence` and
// `pulp design record`. Header-only with standard-library and CHOC
// dependencies only, so tests drive each check directly.
#pragma once

#include <choc/text/choc_JSON.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#include <atomic>
#include <windows.h>
#else
#include <cerrno>
#include <cstdlib>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace pulp::cli::design {

// Reads `fp` to EOF into `out`. True only for a complete read: the loop must
// stop on EOF with no stream error. A read error, or a stop before EOF,
// returns false and leaves `out` empty, so a caller never mistakes partial or
// empty content for the file's real content. Does not close `fp`.
inline bool read_stream_checked(std::FILE* fp, std::string& out) {
    out.clear();
    if (!fp)
        return false;
    std::string data;
    char buf[8192];
    for (;;) {
        const std::size_t n = std::fread(buf, 1, sizeof buf, fp);
        data.append(buf, n);
        if (n < sizeof buf)
            break;
    }
    if (std::ferror(fp) || !std::feof(fp))
        return false;
    out = std::move(data);
    return true;
}

// Whole-file read that reports failure: false when the path is not a regular
// file, cannot be opened, or the read does not complete. A successful read of
// an empty file returns true with `out` empty.
inline bool read_text_file_checked(const std::filesystem::path& p, std::string& out) {
    out.clear();
    std::error_code ec;
    if (!std::filesystem::is_regular_file(p, ec) || ec)
        return false;
#if defined(_WIN32)
    std::FILE* fp = _wfopen(p.c_str(), L"rb");
#else
    std::FILE* fp = std::fopen(p.c_str(), "rb");
#endif
    if (!fp)
        return false;
    const bool ok = read_stream_checked(fp, out);
    std::fclose(fp);
    return ok;
}

// Atomic write: a full write to a uniquely named sibling temp file, verified,
// then a rename over the destination, so a crash or full disk leaves the
// previous file intact. The temp file is created exclusively and never follows
// a symlink, so a pre-created link at a guessable name cannot redirect the
// write, and concurrent writers never share a temp path. An existing regular
// destination keeps its mode; a new file is 0644.
inline bool write_text_file_atomic(const std::filesystem::path& p, const std::string& content) {
    namespace fs = std::filesystem;
    fs::path dir = p.parent_path();
    if (dir.empty())
        dir = ".";
#if defined(_WIN32)
    fs::path tmp;
    FILE* fp = nullptr;
    for (int attempt = 0; attempt < 16 && !fp; ++attempt) {
        static std::atomic<unsigned> counter{0};
        tmp = dir /
              (p.filename().string() + ".pulp-tmp." + std::to_string(GetCurrentProcessId()) + "." +
               std::to_string(counter.fetch_add(1)) + "." + std::to_string(GetTickCount64()));
        fp = _wfopen(tmp.c_str(), L"wbx"); // 'x': fail if the path exists
    }
    if (!fp)
        return false;
    bool ok = std::fwrite(content.data(), 1, content.size(), fp) == content.size();
    ok = (std::fflush(fp) == 0) && ok;
    ok = (std::fclose(fp) == 0) && ok;
#else
    const std::string tmpl = (dir / (p.filename().string() + ".pulp-tmp.XXXXXX")).string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    const int fd = ::mkstemp(buf.data()); // O_CREAT|O_EXCL, mode 0600
    if (fd < 0)
        return false;
    const fs::path tmp(buf.data());
    // mkstemp is 0600: keep the destination's mode when it exists, else 0644.
    // The process umask is never touched (it is process-wide and racy).
    mode_t mode = 0644;
    struct stat st;
    if (::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode))
        mode = st.st_mode & 07777;
    ::fchmod(fd, mode);
    bool ok = true;
    const char* data = content.data();
    size_t left = content.size();
    while (left > 0 && ok) {
        const ssize_t n = ::write(fd, data, left);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            ok = false;
        } else {
            data += n;
            left -= static_cast<size_t>(n);
        }
    }
    ok = (::fsync(fd) == 0 || errno == EINVAL || errno == ENOTSUP) && ok;
    ok = (::close(fd) == 0) && ok;
#endif
    std::error_code ec;
    if (!ok) {
        fs::remove(tmp, ec);
        return false;
    }
    fs::rename(tmp, p, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

// choc::json::parse reads one top-level value and ignores what follows, so
// `{"a": 1} trailing` parses as `{"a": 1}`. This finds where the top-level
// object or array ends (skipping string contents) so a caller can require
// that only whitespace follows. npos when the text is not an object/array or
// never closes.
inline std::size_t end_of_top_level_json_value(std::string_view text) {
    std::size_t i = text.find_first_not_of(" \t\r\n");
    if (i == std::string_view::npos || (text[i] != '{' && text[i] != '['))
        return std::string_view::npos;
    int depth = 0;
    bool in_string = false;
    for (; i < text.size(); ++i) {
        const char c = text[i];
        if (in_string) {
            if (c == '\\')
                ++i;
            else if (c == '"')
                in_string = false;
            continue;
        }
        if (c == '"')
            in_string = true;
        else if (c == '{' || c == '[')
            ++depth;
        else if ((c == '}' || c == ']') && --depth == 0)
            return i + 1;
    }
    return std::string_view::npos;
}

// Parses `text` as one complete JSON object or array; nullopt for a syntax
// error, an unterminated value, or anything but whitespace after it.
inline std::optional<choc::value::Value> parse_json_document(std::string_view text) {
    const std::size_t end = end_of_top_level_json_value(text);
    if (end == std::string_view::npos)
        return std::nullopt;
    if (text.find_first_not_of(" \t\r\n", end) != std::string_view::npos)
        return std::nullopt;
    try {
        return choc::json::parse(text.substr(0, end));
    } catch (...) {
        // Catch-all: this CLI co-links Yoga (-fno-rtti), which shadows
        // std::exception's typeinfo so choc's ParseError slips a typed catch.
        return std::nullopt;
    }
}

// True when `raw` is a ledger that parse_ledger reads without dropping
// anything: one whole JSON object whose optional "assets" is an array of
// objects that each carry a non-empty string "name". parse_ledger silently
// skips anything else, so a ledger failing this check would be rewritten
// without those entries and the recorded history lost.
inline bool ledger_json_is_intact(std::string_view raw) {
    const auto doc = parse_json_document(raw);
    if (!doc || !doc->isObject())
        return false;
    try {
        if (!doc->hasObjectMember("assets"))
            return true;
        const auto assets = (*doc)["assets"];
        if (!assets.isArray())
            return false;
        for (uint32_t i = 0; i < assets.size(); ++i) {
            const auto asset = assets[i];
            if (!asset.isObject() || !asset.hasObjectMember("name") || !asset["name"].isString() ||
                asset["name"].getString().empty())
                return false;
        }
    } catch (...) {
        return false;
    }
    return true;
}

} // namespace pulp::cli::design
