#include "tools/cli/sdk_release_list.hpp"

#include <catch2/catch_test_macros.hpp>

#include <map>
#include <string>
#include <vector>

namespace sr = pulp::cli::sdk_releases;

namespace {

std::string release(const std::string& tag, bool prerelease = false, bool draft = false) {
    return "{\"tag_name\":\"" + tag + "\",\"draft\":" + (draft ? "true" : "false")
           + ",\"prerelease\":" + (prerelease ? "true" : "false")
           + ",\"author\":{\"login\":\"bot\"}}";
}

std::string array(const std::vector<std::string>& items) {
    std::string out = "[";
    for (size_t i = 0; i < items.size(); ++i) out += (i ? "," : "") + items[i];
    return out + "]";
}

const std::string kFirst = "https://api.github.test/repos/o/r/releases?per_page=100";
const std::string kSecond = "https://api.github.test/repos/o/r/releases?per_page=100&page=2";

std::string link_next(const std::string& url) {
    return "HTTP/2 200\r\nlink: <" + url + ">; rel=\"next\", <" + url + ">; rel=\"last\"\r\n\r\n";
}

// A fake API serving fixed pages by URL; counts requests per URL.
struct FakeApi {
    std::map<std::string, sr::Page> pages;
    std::vector<std::string> requested;
    sr::FetchPage fetcher() {
        return [this](const std::string& url) -> std::optional<sr::Page> {
            requested.push_back(url);
            auto it = pages.find(url);
            if (it == pages.end()) return std::nullopt;
            return it->second;
        };
    }
};

}  // namespace

TEST_CASE("sdk release list: only vX.Y.Z tags count", "[cli][sdk]") {
    CHECK(sr::is_sdk_tag("v0.1.0"));
    CHECK(sr::is_sdk_tag("v12.345.6"));
    CHECK_FALSE(sr::is_sdk_tag("0.1.0"));
    CHECK_FALSE(sr::is_sdk_tag("v1.2"));
    CHECK_FALSE(sr::is_sdk_tag("v1.2.3-rc1"));
    CHECK_FALSE(sr::is_sdk_tag("v1.2.3."));
    CHECK_FALSE(sr::is_sdk_tag("artifact/pulp-view-audio/abc123"));
    CHECK_FALSE(sr::is_sdk_tag(""));
}

TEST_CASE("sdk release list: a page skips prereleases, drafts and non-SDK tags", "[cli][sdk]") {
    auto body = array({release("artifact/pulp-view-audio/0123abc", true),
                       release("v1.2.0"), release("v1.3.0-rc1", true),
                       release("v9.9.9", false, true), release("v1.1.0")});
    CHECK(sr::parse_release_versions(body) == std::vector<std::string>{"1.2.0", "1.1.0"});
    CHECK_THROWS(sr::parse_release_versions("{\"message\":\"rate limited\"}"));
}

TEST_CASE("sdk release list: next link comes from the last header block", "[cli][sdk]") {
    CHECK(sr::next_link(link_next(kSecond)) == kSecond);
    CHECK_FALSE(sr::next_link("HTTP/2 200\r\ncontent-type: x\r\n\r\n").has_value());
    CHECK_FALSE(sr::next_link("HTTP/2 200\r\nlink: <" + kFirst + ">; rel=\"prev\"\r\n\r\n")
                    .has_value());
    // A redirect's Link header does not leak into the final response.
    CHECK_FALSE(sr::next_link("HTTP/2 301\r\nlink: <" + kSecond + ">; rel=\"next\"\r\n\r\n"
                              "HTTP/2 200\r\n\r\n").has_value());
}

TEST_CASE("sdk release list: follows pages and finds a release past a prerelease page",
          "[cli][sdk]") {
    FakeApi api;
    api.pages[kFirst] = {link_next(kSecond),
                         array({release("artifact/a/1", true), release("artifact/b/2", true),
                                release("v2.0.0")})};
    api.pages[kSecond] = {"HTTP/2 200\r\n\r\n", array({release("v1.9.0"), release("v1.8.0")})};

    auto out = sr::collect(kFirst, api.fetcher());
    CHECK_FALSE(out.failed);
    CHECK_FALSE(out.truncated);
    CHECK(out.versions == std::vector<std::string>{"2.0.0", "1.9.0", "1.8.0"});
    CHECK(api.requested == std::vector<std::string>{kFirst, kSecond});
}

TEST_CASE("sdk release list: a version repeated across pages is listed once", "[cli][sdk]") {
    FakeApi api;
    api.pages[kFirst] = {link_next(kSecond), array({release("v1.0.0")})};
    api.pages[kSecond] = {"", array({release("v1.0.0"), release("v0.9.0")})};
    CHECK(sr::collect(kFirst, api.fetcher()).versions
          == std::vector<std::string>{"1.0.0", "0.9.0"});
}

TEST_CASE("sdk release list: stops at the page cap and says so", "[cli][sdk]") {
    // Every page links to another one.
    sr::FetchPage endless = [](const std::string& url) -> std::optional<sr::Page> {
        auto n = url.size();
        return sr::Page{link_next(url + "&x"), array({release("v1.0." + std::to_string(n))})};
    };
    auto out = sr::collect(kFirst, endless, 3);
    CHECK(out.truncated);
    CHECK_FALSE(out.failed);
    CHECK(out.versions.size() == 3);

    // Exactly the cap with no next link is not truncated.
    FakeApi api;
    api.pages[kFirst] = {"", array({release("v1.0.0")})};
    CHECK_FALSE(sr::collect(kFirst, api.fetcher(), 1).truncated);
}

TEST_CASE("sdk release list: a failed or malformed page fails the listing", "[cli][sdk]") {
    FakeApi api;
    api.pages[kFirst] = {link_next(kSecond), array({release("v1.0.0")})};
    auto missing = sr::collect(kFirst, api.fetcher());
    CHECK(missing.failed);

    api.pages[kSecond] = {"", "<html>proxy error</html>"};
    CHECK(sr::collect(kFirst, api.fetcher()).failed);
}

TEST_CASE("sdk release list: a next link on another host is not followed", "[cli][sdk]") {
    FakeApi api;
    api.pages[kFirst] = {link_next("https://evil.test/releases?page=2"),
                         array({release("v1.0.0")})};
    auto out = sr::collect(kFirst, api.fetcher());
    CHECK(out.versions == std::vector<std::string>{"1.0.0"});
    CHECK(api.requested.size() == 1);
}
