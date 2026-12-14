#pragma once

// Collects the SDK versions `pulp sdk available` prints from a paginated
// GitHub releases API. The network fetch is injected so the page walk, the
// release filter and the page cap are testable without a network.

#include <choc/text/choc_JSON.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace pulp::cli::sdk_releases {

// One fetched page: the raw response headers and the JSON body.
struct Page {
    std::string headers;
    std::string body;
};

// Returns nullopt when the page could not be fetched.
using FetchPage = std::function<std::optional<Page>(const std::string& url)>;

struct Listing {
    std::vector<std::string> versions; // "X.Y.Z", newest first, each once
    bool truncated = false;            // more pages existed past the cap
    bool failed = false;               // a page could not be fetched or parsed
    std::string error;
};

// Pages walked before the listing is declared truncated.
inline constexpr int kMaxPages = 10;

// True for exactly `vX.Y.Z`. Prerelease suffixes and namespaced tags such as
// `artifact/<name>/<sha>` are not SDK releases.
inline bool is_sdk_tag(std::string_view tag) {
    if (tag.size() < 6 || tag.front() != 'v')
        return false;
    int groups = 0;
    bool digit_seen = false;
    for (char c : tag.substr(1)) {
        if (std::isdigit(static_cast<unsigned char>(c))) {
            digit_seen = true;
        } else if (c == '.' && digit_seen && groups < 2) {
            ++groups;
            digit_seen = false;
        } else {
            return false;
        }
    }
    return groups == 2 && digit_seen;
}

// SDK versions on one releases page, in API order. Drafts and prereleases are
// skipped. Throws on a body that is not a JSON array.
inline std::vector<std::string> parse_release_versions(const std::string& body) {
    auto doc = choc::json::parse(body);
    if (!doc.isArray())
        throw std::runtime_error("releases response is not a JSON array");
    std::vector<std::string> out;
    for (const auto& release : doc) {
        if (!release.isObject() || !release.hasObjectMember("tag_name"))
            continue;
        auto flag = [&](const char* key) {
            return release.hasObjectMember(key) && release[key].isBool() && release[key].getBool();
        };
        if (flag("draft") || flag("prerelease"))
            continue;
        std::string tag;
        if (release["tag_name"].isString())
            tag = std::string(release["tag_name"].getString());
        if (is_sdk_tag(tag))
            out.push_back(tag.substr(1));
    }
    return out;
}

// The `rel="next"` target of the final header block (redirects stack blocks).
inline std::optional<std::string> next_link(const std::string& headers) {
    std::string last_block;
    std::size_t pos = 0;
    while (pos < headers.size()) {
        auto eol = headers.find('\n', pos);
        if (eol == std::string::npos)
            eol = headers.size();
        std::string line = headers.substr(pos, eol - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind("HTTP/", 0) == 0)
            last_block.clear();
        last_block += line + "\n";
        pos = eol + 1;
    }
    pos = 0;
    while (pos < last_block.size()) {
        auto eol = last_block.find('\n', pos);
        std::string line = last_block.substr(pos, eol - pos);
        pos = eol + 1;
        std::string lower = line;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lower.rfind("link:", 0) != 0)
            continue;
        std::size_t at = 5;
        while (at < line.size()) {
            auto open = line.find('<', at);
            auto close = line.find('>', open == std::string::npos ? at : open);
            if (open == std::string::npos || close == std::string::npos)
                break;
            auto next_open = line.find('<', close);
            std::string params =
                line.substr(close + 1, next_open == std::string::npos ? std::string::npos
                                                                      : next_open - close - 1);
            if (params.find("rel=\"next\"") != std::string::npos)
                return line.substr(open + 1, close - open - 1);
            at = close + 1;
        }
    }
    return std::nullopt;
}

// The scheme and host of a URL ("https://api.github.com"), empty if absent.
inline std::string url_origin(const std::string& url) {
    auto scheme = url.find("://");
    if (scheme == std::string::npos)
        return {};
    auto slash = url.find('/', scheme + 3);
    return url.substr(0, slash);
}

// Walks `Link: rel="next"` from `first_url` for at most `max_pages` pages.
// A next link on another origin is not followed.
inline Listing collect(const std::string& first_url, const FetchPage& fetch,
                       int max_pages = kMaxPages) {
    Listing out;
    std::string url = first_url;
    const std::string origin = url_origin(first_url);
    for (int page = 0; page < max_pages; ++page) {
        auto got = fetch(url);
        if (!got) {
            out.failed = true;
            out.error = "could not fetch " + url;
            return out;
        }
        try {
            for (auto& v : parse_release_versions(got->body)) {
                if (std::find(out.versions.begin(), out.versions.end(), v) == out.versions.end())
                    out.versions.push_back(std::move(v));
            }
        } catch (const std::exception& e) {
            out.failed = true;
            out.error = e.what();
            return out;
        }
        auto next = next_link(got->headers);
        if (!next || url_origin(*next) != origin)
            return out;
        if (page + 1 == max_pages) {
            out.truncated = true;
            return out;
        }
        url = *next;
    }
    return out;
}

} // namespace pulp::cli::sdk_releases
