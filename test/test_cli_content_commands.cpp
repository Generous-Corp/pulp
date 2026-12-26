// SPDX-License-Identifier: MIT

#include <catch2/catch_test_macros.hpp>

#include "../tools/cli/content_commands.hpp"
#include "../tools/cli/kit_commands.hpp"

#include "../core/content/src/content_copy.hpp"
#include "../external/miniz/miniz.h"

#include <pulp/runtime/crypto.hpp>
#include <pulp/state/content_registry.hpp>

#include <choc/text/choc_JSON.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iterator>
#include <iostream>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#include <sys/stat.h>
#endif

namespace fs = std::filesystem;
using pulp::cli::content::cmd_content;
using pulp::state::ContentCapabilityManifest;
using pulp::state::ContentRegistry;

namespace {

struct TempDir {
    fs::path path;

    TempDir() {
        static std::atomic<int> seq{0};
        path = fs::temp_directory_path() /
               ("pulp-cli-content-test-" +
                std::to_string(reinterpret_cast<std::uintptr_t>(this)) + "-" +
                std::to_string(seq.fetch_add(1)));
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

fs::path repo_root() {
#ifdef PULP_SOURCE_DIR
    return fs::path(PULP_SOURCE_DIR);
#else
    return fs::current_path();
#endif
}

void write_file(const fs::path& path, const std::string& body) {
    fs::create_directories(path.parent_path());
    std::ofstream f(path, std::ios::binary);
    f << body;
}

std::string read_file(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return {};
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

std::string capture_stdout_for(const std::function<int()>& fn, int& exit_code) {
    std::ostringstream captured;
    auto* old = std::cout.rdbuf(captured.rdbuf());
    exit_code = fn();
    std::cout.rdbuf(old);
    return captured.str();
}

std::string capture_stderr_for(const std::function<int()>& fn, int& exit_code) {
    std::ostringstream captured;
    auto* old = std::cerr.rdbuf(captured.rdbuf());
    exit_code = fn();
    std::cerr.rdbuf(old);
    return captured.str();
}

fs::path write_archive_without_hashes(const fs::path& archive,
                                      const fs::path& source_root) {
    mz_zip_archive zip{};
    REQUIRE(mz_zip_writer_init_file(&zip, archive.string().c_str(), 0));
    std::error_code ec;
    for (fs::recursive_directory_iterator it(source_root, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const auto rel = fs::relative(it->path(), source_root, ec).generic_string();
        std::ifstream file(it->path(), std::ios::binary);
        std::string body((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        REQUIRE(mz_zip_writer_add_mem(&zip, rel.c_str(), body.data(), body.size(),
                                      MZ_DEFAULT_COMPRESSION));
    }
    REQUIRE(mz_zip_writer_finalize_archive(&zip));
    mz_zip_writer_end(&zip);
    return archive;
}

// A hash-listed archive of `source_root` plus `extra_files` (archive path,
// body), each listed and hashed like the tree's own files.
fs::path write_archive_with_extra_files(
    const fs::path& archive, const fs::path& source_root,
    const std::vector<std::pair<std::string, std::string>>& extra_files) {
    mz_zip_archive zip{};
    REQUIRE(mz_zip_writer_init_file(&zip, archive.string().c_str(), 0));
    std::error_code ec;
    std::vector<std::pair<std::string, std::string>> hashes;
    for (fs::recursive_directory_iterator it(source_root, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (!it->is_regular_file(ec))
            continue;
        const auto rel = fs::relative(it->path(), source_root, ec).generic_string();
        std::ifstream file(it->path(), std::ios::binary);
        std::string body((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        REQUIRE(mz_zip_writer_add_mem(&zip, rel.c_str(), body.data(), body.size(),
                                      MZ_DEFAULT_COMPRESSION));
        hashes.push_back({rel, "sha256-" + pulp::runtime::sha256_hex(body)});
    }
    for (const auto& [rel, body] : extra_files) {
        REQUIRE(mz_zip_writer_add_mem(&zip, rel.c_str(), body.data(), body.size(),
                                      MZ_DEFAULT_COMPRESSION));
        hashes.push_back({rel, "sha256-" + pulp::runtime::sha256_hex(body)});
    }
    std::sort(hashes.begin(), hashes.end());
    std::string sha_manifest = "{\n  \"schema\": \"pulp-files-sha256-v1\",\n  \"files\": {";
    for (std::size_t i = 0; i < hashes.size(); ++i) {
        sha_manifest += i == 0 ? "\n" : ",\n";
        sha_manifest += "    \"" + hashes[i].first + "\": \"" + hashes[i].second + "\"";
    }
    sha_manifest += "\n  }\n}\n";
    REQUIRE(mz_zip_writer_add_mem(&zip, "files.sha256.json", sha_manifest.data(),
                                  sha_manifest.size(), MZ_DEFAULT_COMPRESSION));
    REQUIRE(mz_zip_writer_finalize_archive(&zip));
    mz_zip_writer_end(&zip);
    return archive;
}

fs::path write_archive_with_unlisted_payload(const fs::path& archive,
                                             const fs::path& source_root) {
    mz_zip_archive zip{};
    REQUIRE(mz_zip_writer_init_file(&zip, archive.string().c_str(), 0));
    std::error_code ec;
    std::vector<std::pair<std::string, std::string>> hashes;
    for (fs::recursive_directory_iterator it(source_root, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const auto rel = fs::relative(it->path(), source_root, ec).generic_string();
        std::ifstream file(it->path(), std::ios::binary);
        std::string body((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        REQUIRE(mz_zip_writer_add_mem(&zip, rel.c_str(), body.data(), body.size(),
                                      MZ_DEFAULT_COMPRESSION));
        hashes.push_back({rel, "sha256-" + pulp::runtime::sha256_hex(body)});
    }
    std::sort(hashes.begin(), hashes.end());
    std::string sha_manifest = "{\n  \"schema\": \"pulp-files-sha256-v1\",\n  \"files\": {";
    for (std::size_t i = 0; i < hashes.size(); ++i) {
        sha_manifest += i == 0 ? "\n" : ",\n";
        sha_manifest += "    \"" + hashes[i].first + "\": \"" + hashes[i].second + "\"";
    }
    sha_manifest += "\n  }\n}\n";
    REQUIRE(mz_zip_writer_add_mem(&zip, "files.sha256.json",
                                  sha_manifest.data(), sha_manifest.size(),
                                  MZ_DEFAULT_COMPRESSION));
    const std::string extra = "not declared in files.sha256.json";
    REQUIRE(mz_zip_writer_add_mem(&zip, "extras/unlisted.txt",
                                  extra.data(), extra.size(),
                                  MZ_DEFAULT_COMPRESSION));
    REQUIRE(mz_zip_writer_finalize_archive(&zip));
    mz_zip_writer_end(&zip);
    return archive;
}

}  // namespace

TEST_CASE("pulp content validates the content-pack fixture",
          "[cli][content]") {
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    REQUIRE(cmd_content({"validate", fixture.string(), "--json"}) == 0);
}

TEST_CASE("pulp content installs, lists, reveals, and removes data-only packs",
          "[cli][content]") {
    TempDir data;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    const std::string plugin = "dev.pulp.fixtures.content-target";
    const std::string pack_id = "dev.pulp.fixtures.basic-content-pack";

    REQUIRE(cmd_content({"install", fixture.string(), "--plugin", plugin,
                         "--root", data.path.string(), "--yes"}) == 0);

    const auto installed = data.path / "Content" / plugin / pack_id / "0.1.0";
    REQUIRE(fs::exists(installed / "pulp.package.json"));
    REQUIRE(fs::exists(installed / "presets" / "init.json"));
    REQUIRE(fs::exists(installed / "themes" / "dark.json"));
    REQUIRE(fs::exists(installed / "samples" / "kick.wav"));
    REQUIRE(fs::exists(installed / "sample-banks" / "basic.bank.json"));
    REQUIRE(fs::exists(installed / "wavetables" / "sine.wavetable.json"));
    REQUIRE(fs::exists(data.path / "Content" / "index.json"));
    const auto manifest_sha =
        "sha256-" + pulp::runtime::sha256_hex(read_file(fixture / "pulp.package.json"));
    const auto index_after_install = read_file(data.path / "Content" / "index.json");
    REQUIRE(index_after_install.find(pack_id) != std::string::npos);
    REQUIRE(index_after_install.find(R"("plugin_id":")" + plugin + R"(")")
            != std::string::npos);
    REQUIRE(index_after_install.find(R"("manifest_sha256":")" + manifest_sha + R"(")")
            != std::string::npos);

    REQUIRE(cmd_content({"list", "--plugin", plugin, "--root", data.path.string(), "--json"}) == 0);
    REQUIRE(cmd_content({"reveal", pack_id, "--plugin", plugin,
                         "--version", "0.1.0", "--root", data.path.string()}) == 0);

    write_file(data.path / "Content" / plugin / "UserPresets" / "mine.json", "{}\n");
    int remove_rc = 0;
    const auto remove_out = capture_stdout_for([&] {
        return cmd_content({"remove", pack_id, "--plugin", plugin,
                            "--version", "0.1.0", "--root", data.path.string(), "--yes"});
    }, remove_rc);
    REQUIRE(remove_rc == 0);
    // The OK line names the path it deleted (parity with `tool uninstall`).
    REQUIRE(remove_out.find("Removed content pack " + pack_id) != std::string::npos);
    REQUIRE(remove_out.find("(removed ") != std::string::npos);
    REQUIRE(remove_out.find(installed.string()) != std::string::npos);
    REQUIRE_FALSE(fs::exists(installed));
    REQUIRE(fs::exists(data.path / "Content" / plugin / "UserPresets" / "mine.json"));
}

TEST_CASE("pulp content install refuses a pack above --max-pack-bytes before extracting",
          "[cli][content]") {
    TempDir data;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    const std::string plugin = "dev.pulp.fixtures.content-target";
    // 1 MiB of whitespace around a valid theme: a few hundred bytes on disk, a
    // megabyte once inflated.
    const std::string padded =
        std::string(std::size_t{1} << 20, ' ') + R"json({"name":"Padded"})json";
    const auto archive = write_archive_with_extra_files(data.path / "padded.pulpcontent", fixture,
                                                        {{"themes/padded.json", padded}});

    REQUIRE(cmd_content({"validate", archive.string(), "--max-pack-bytes", "65536"}) == 1);
    REQUIRE(cmd_content({"install", archive.string(), "--plugin", plugin, "--root",
                         data.path.string(), "--yes", "--max-pack-bytes", "65536"}) == 1);
    REQUIRE_FALSE(fs::exists(data.path / "Content"));
    REQUIRE(cmd_content({"install", archive.string(), "--plugin", plugin, "--root",
                         data.path.string(), "--yes", "--max-pack-bytes", "0"}) == 2);

    // Positive control: under the default caps the same archive installs whole.
    REQUIRE(cmd_content({"validate", archive.string()}) == 0);
    REQUIRE(cmd_content({"install", archive.string(), "--plugin", plugin, "--root",
                         data.path.string(), "--yes"}) == 0);
    const auto extracted = data.path / "Content" / plugin / "dev.pulp.fixtures.basic-content-pack" /
                           "0.1.0" / "themes" / "padded.json";
    REQUIRE(fs::exists(extracted));
    REQUIRE(fs::file_size(extracted) == padded.size());
}

TEST_CASE("pulp content install writes the index atomically with no temp sidecar",
          "[cli][content][reliability]") {
    TempDir data;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    const std::string plugin = "dev.pulp.fixtures.content-target";

    REQUIRE(cmd_content({"install", fixture.string(), "--plugin", plugin,
                         "--root", data.path.string(), "--yes"}) == 0);

    const auto index = data.path / "Content" / "index.json";
    REQUIRE(fs::exists(index));
    // The atomic temp-then-rename must leave the index in place and never leak
    // its sibling staging file.
    REQUIRE_FALSE(fs::exists(data.path / "Content" / "index.json.tmp"));
    // A fully-written (not truncated) index parses as valid JSON.
    REQUIRE_NOTHROW(choc::json::parse(read_file(index)));
}

TEST_CASE("pulp content install refuses to overwrite an installed pack version",
          "[cli][content]") {
    TempDir data;
    TempDir changed_pack;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    const std::string plugin = "dev.pulp.fixtures.content-target";
    const std::string pack_id = "dev.pulp.fixtures.basic-content-pack";

    REQUIRE(cmd_content({"install", fixture.string(), "--plugin", plugin,
                         "--root", data.path.string(), "--yes"}) == 0);
    const auto installed = data.path / "Content" / plugin / pack_id / "0.1.0";
    const auto original = read_file(installed / "presets" / "init.json");

    fs::copy(fixture, changed_pack.path,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    write_file(changed_pack.path / "presets" / "init.json", "{\"name\":\"Should Not Install\"}\n");

    REQUIRE(cmd_content({"install", changed_pack.path.string(), "--plugin", plugin,
                         "--root", data.path.string(), "--yes"}) == 1);
    REQUIRE(read_file(installed / "presets" / "init.json") == original);
}

TEST_CASE("pulp content install is visible through ContentRegistry",
          "[cli][content]") {
    TempDir data;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    const std::string plugin = "dev.pulp.fixtures.content-target";

    REQUIRE(cmd_content({"install", fixture.string(), "--plugin", plugin,
                         "--root", data.path.string(), "--yes"}) == 0);

    ContentCapabilityManifest manifest;
    manifest.plugin_id = plugin;
    manifest.capabilities = {
        "content.presets.v1",
        "content.samples.v1",
        "content.sample-banks.v1",
        "content.wavetables.v1"
    };
    manifest.content_kinds = {"presets", "samples", "sample-banks", "wavetables"};

    ContentRegistry registry(data.path);
    auto packs = registry.packs_for_plugin(manifest);
    REQUIRE(packs.size() == 1);
    REQUIRE(packs.front().id == "dev.pulp.fixtures.basic-content-pack");
    REQUIRE(packs.front().presets.size() == 1);
    REQUIRE(packs.front().samples.size() == 1);
    REQUIRE(packs.front().sample_banks.size() == 1);
    REQUIRE(packs.front().wavetables.size() == 1);

    auto presets = registry.presets_for_plugin(manifest);
    REQUIRE(presets.size() == 1);
    REQUIRE(presets.front().is_factory);
    REQUIRE(presets.front().folder == "Basic Content Pack");
}

TEST_CASE("pulp content commands reject unsafe path components before mutation",
          "[cli][content][security]") {
    TempDir data;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    const std::string plugin = "dev.pulp.fixtures.content-target";
    const std::string pack_id = "dev.pulp.fixtures.basic-content-pack";

    REQUIRE(cmd_content({"install", fixture.string(), "--plugin", "../outside",
                         "--root", data.path.string(), "--yes"}) == 1);
    REQUIRE_FALSE(fs::exists(data.path / "Content"));
    REQUIRE_FALSE(fs::exists(data.path / "outside"));

    REQUIRE(cmd_content({"install", fixture.string(), "--plugin", "bad:plugin",
                         "--root", data.path.string(), "--yes"}) == 1);
    REQUIRE_FALSE(fs::exists(data.path / "Content"));

    REQUIRE(cmd_content({"install", fixture.string(), "--plugin", plugin,
                         "--root", data.path.string(), "--yes"}) == 0);
    const auto installed = data.path / "Content" / plugin / pack_id / "0.1.0";
    REQUIRE(fs::exists(installed / "pulp.package.json"));

    REQUIRE(cmd_content({"update", fixture.string(), "--plugin", "bad/plugin",
                         "--root", data.path.string(), "--yes"}) == 1);
    REQUIRE(fs::exists(installed / "pulp.package.json"));

    REQUIRE(cmd_content({"remove", "../outside", "--plugin", plugin,
                         "--root", data.path.string(), "--yes"}) == 1);
    REQUIRE(fs::exists(installed / "pulp.package.json"));

    REQUIRE(cmd_content({"remove", pack_id, "--plugin", plugin,
                         "--version", "../0.1.0", "--root", data.path.string(), "--yes"}) == 1);
    REQUIRE(fs::exists(installed / "pulp.package.json"));

    REQUIRE(cmd_content({"reveal", pack_id, "--plugin", "../outside",
                         "--version", "0.1.0", "--root", data.path.string()}) == 1);
    REQUIRE(cmd_content({"reveal", pack_id, "--plugin", plugin,
                         "--version", "0.1.0", "--root", data.path.string()}) == 0);
}

TEST_CASE("pulp content install rejects symlinked directory entries before copy",
          "[cli][content][security]") {
    TempDir data;
    TempDir pack;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    fs::copy(fixture, pack.path,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing);

    std::error_code ec;
    fs::remove(pack.path / "presets" / "init.json", ec);
    fs::create_symlink(fixture / "presets" / "init.json",
                       pack.path / "presets" / "init.json",
                       ec);
    if (ec) {
        SUCCEED("filesystem does not allow symlink creation in this test environment");
        return;
    }

    REQUIRE(cmd_content({"install", pack.path.string(),
                         "--plugin", "dev.pulp.fixtures.content-target",
                         "--root", data.path.string(), "--yes"}) == 1);
    REQUIRE_FALSE(fs::exists(data.path / "Content"));
}

TEST_CASE("pulp content install rejects a hard-linked file before copy",
          "[cli][content][security][links]") {
    // A hard link inside the pack to a file outside it: the name is inside,
    // the bytes are not, and no path check can tell them apart.
    TempDir data;
    TempDir pack;
    TempDir outside;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    fs::copy(fixture, pack.path,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    const auto target = pack.path / "presets" / "init.json";
    fs::copy_file(target, outside.path / "init.json", fs::copy_options::overwrite_existing);
    fs::remove(target);
    std::error_code ec;
    fs::create_hard_link(outside.path / "init.json", target, ec);
    if (ec == std::errc::operation_not_supported || ec == std::errc::cross_device_link)
        SKIP("the temp filesystem does not support hard links here: " + ec.message());
    INFO("create_hard_link: " << ec.message());
    REQUIRE_FALSE(ec);
    REQUIRE(fs::hard_link_count(target) == 2);
    REQUIRE(
        cmd_content({"install", pack.path.string(), "--plugin", "dev.pulp.fixtures.content-target",
                     "--root", data.path.string(), "--yes"}) == 1);
    REQUIRE_FALSE(fs::exists(data.path / "Content"));

    // Control: the same pack with its own copy of the file installs.
    fs::remove(target);
    fs::copy_file(outside.path / "init.json", target);
    REQUIRE(
        cmd_content({"install", pack.path.string(), "--plugin", "dev.pulp.fixtures.content-target",
                     "--root", data.path.string(), "--yes"}) == 0);
}

TEST_CASE("pulp content install and update reject bare manifest files before mutation",
          "[cli][content][security]") {
    TempDir data;
    TempDir pack;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    const std::string plugin = "dev.pulp.fixtures.content-target";
    const std::string pack_id = "dev.pulp.fixtures.basic-content-pack";

    fs::copy(fixture, pack.path,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    write_file(pack.path / "unrelated-secret.txt", "not content\n");

    REQUIRE(cmd_content({"install", (pack.path / "pulp.package.json").string(),
                         "--plugin", plugin,
                         "--root", data.path.string(),
                         "--yes"}) == 1);
    REQUIRE_FALSE(fs::exists(data.path / "Content"));

    REQUIRE(cmd_content({"install", pack.path.string(), "--plugin", plugin,
                         "--root", data.path.string(), "--yes"}) == 0);
    const auto installed = data.path / "Content" / plugin / pack_id / "0.1.0";
    const auto original = read_file(installed / "presets" / "init.json");

    write_file(pack.path / "presets" / "init.json", "{\"name\":\"Should Not Update\"}\n");
    REQUIRE(cmd_content({"update", (pack.path / "pulp.package.json").string(),
                         "--plugin", plugin,
                         "--root", data.path.string(),
                         "--yes"}) == 1);
    REQUIRE(read_file(installed / "presets" / "init.json") == original);
    REQUIRE_FALSE(fs::exists(installed / "unrelated-secret.txt"));
}

TEST_CASE("pulp content preview reports runtime compatibility and reload policy",
          "[cli][content]") {
    TempDir tmp;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    const auto runtime = tmp.path / "pulp.plugin-runtime.json";
    write_file(runtime, R"json({
  "schema": "pulp.plugin-runtime.v1",
  "pluginId": "dev.pulp.fixtures.content-target",
  "content": {
    "capabilities": ["content.presets.v1", "content.themes.v1"],
    "kinds": ["presets", "themes"],
    "reload": {
      "hotReloadKinds": ["themes"],
      "manualRescanKinds": ["presets"]
    }
  }
})json");

    int exit_code = -1;
    const auto output = capture_stdout_for([&] {
        return cmd_content({"preview", fixture.string(),
                            "--plugin-runtime", runtime.string(),
                            "--plugin", "dev.pulp.fixtures.content-target",
                            "--json"});
    }, exit_code);

    REQUIRE(exit_code == 0);
    REQUIRE(output.find("\"ok\":true") != std::string::npos);
    REQUIRE(output.find("\"plugin_id\":\"dev.pulp.fixtures.content-target\"") != std::string::npos);
    REQUIRE(output.find("\"kind\":\"presets\",\"policy\":\"manual-rescan\"") != std::string::npos);
    REQUIRE(output.find("\"kind\":\"themes\",\"policy\":\"hot-reload\"") != std::string::npos);
    REQUIRE(output.find("\"requires_restart\":false") != std::string::npos);

    const auto mismatch = capture_stdout_for([&] {
        return cmd_content({"preview", fixture.string(),
                            "--plugin-runtime", runtime.string(),
                            "--plugin", "dev.pulp.other",
                            "--json"});
    }, exit_code);
    REQUIRE(exit_code == 1);
    REQUIRE(mismatch.find("plugin-mismatch") != std::string::npos);
}

TEST_CASE("pulp content update replaces a local pack version without touching user files",
          "[cli][content]") {
    TempDir data;
    TempDir updated_pack;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    const std::string plugin = "dev.pulp.fixtures.content-target";
    const std::string pack_id = "dev.pulp.fixtures.basic-content-pack";

    REQUIRE(cmd_content({"install", fixture.string(), "--plugin", plugin,
                         "--root", data.path.string(), "--yes"}) == 0);
    const auto installed = data.path / "Content" / plugin / pack_id / "0.1.0";
    write_file(data.path / "Content" / plugin / "UserPresets" / "mine.json", "{}\n");

    fs::copy(fixture, updated_pack.path,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    write_file(updated_pack.path / "presets" / "init.json", "{\"name\":\"Updated\"}\n");

    REQUIRE(cmd_content({"update", updated_pack.path.string(), "--plugin", plugin,
                         "--root", data.path.string(), "--yes"}) == 0);
    REQUIRE(read_file(installed / "presets" / "init.json").find("Updated") != std::string::npos);
    REQUIRE(fs::exists(data.path / "Content" / plugin / "UserPresets" / "mine.json"));
    REQUIRE_FALSE(fs::exists(installed.parent_path() /
                             ".pulp-content-update-backup-dev.pulp.fixtures.basic-content-pack-0.1.0"));
    const auto index = read_file(data.path / "Content" / "index.json");
    REQUIRE(index.find(pack_id) != std::string::npos);
    REQUIRE(index.find("sha256-" + pulp::runtime::sha256_hex(read_file(updated_pack.path / "pulp.package.json")))
            != std::string::npos);
    REQUIRE(index.find(".pulp-content-update-backup") == std::string::npos);
}

TEST_CASE("pulp content update rejects invalid packs before replacing installed content",
          "[cli][content]") {
    TempDir data;
    TempDir invalid_pack;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    const std::string plugin = "dev.pulp.fixtures.content-target";
    const std::string pack_id = "dev.pulp.fixtures.basic-content-pack";

    REQUIRE(cmd_content({"install", fixture.string(), "--plugin", plugin,
                         "--root", data.path.string(), "--yes"}) == 0);
    const auto installed = data.path / "Content" / plugin / pack_id / "0.1.0";
    const auto original = read_file(installed / "presets" / "init.json");

    write_file(invalid_pack.path / "pulp.package.json", R"json({
  "schema": "pulp-package-v1",
  "id": "dev.pulp.fixtures.basic-content-pack",
  "name": "Invalid Content Pack",
  "version": "0.1.0",
  "license": "MIT",
  "licenses": {"presets": "MIT"},
  "kind": ["source"],
  "capabilities": ["content.presets.v1"],
  "exports": {"presets": ["presets"]},
  "dependencies": {"pulp": [], "packages": []},
  "validation": {},
  "authoring": {
    "createdBy": {"type": "human", "name": "Pulp Tests"},
    "humanReview": {"reviewed": true, "reviewer": "Pulp Tests"}
  }
})json");

    REQUIRE(cmd_content({"update", invalid_pack.path.string(), "--plugin", plugin,
                         "--root", data.path.string(), "--yes"}) == 1);
    REQUIRE(fs::exists(installed / "pulp.package.json"));
    REQUIRE(read_file(installed / "presets" / "init.json") == original);
}

TEST_CASE("pulp content update refused while copying leaves the install and index untouched",
          "[cli][content][security][links]") {
    // The pack passes manifest validation and is refused only while its files
    // are copied, which is after the old update flow had already moved the
    // installed version aside and before it could put it back untouched.
    TempDir data;
    TempDir pack;
    TempDir outside;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    const std::string plugin = "dev.pulp.fixtures.content-target";
    const std::string pack_id = "dev.pulp.fixtures.basic-content-pack";
    fs::copy(fixture, pack.path,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    const auto target = pack.path / "presets" / "init.json";
    fs::copy_file(target, outside.path / "init.json", fs::copy_options::overwrite_existing);
    fs::remove(target);
    std::error_code ec;
    fs::create_hard_link(outside.path / "init.json", target, ec);
    if (ec == std::errc::operation_not_supported || ec == std::errc::cross_device_link)
        SKIP("the temp filesystem does not support hard links here: " + ec.message());
    INFO("create_hard_link: " << ec.message());
    REQUIRE_FALSE(ec);

    SECTION("an installed pack and its index stay byte-identical") {
        REQUIRE(cmd_content({"install", fixture.string(), "--plugin", plugin, "--root",
                             data.path.string(), "--yes"}) == 0);
        const auto plugin_dir = data.path / "Content" / plugin / pack_id;
        const auto installed = plugin_dir / "0.1.0";
        const auto preset_before = read_file(installed / "presets" / "init.json");
        const auto manifest_before = read_file(installed / "pulp.package.json");
        const auto index_before = read_file(data.path / "Content" / "index.json");
        // The index is written by replacing the file, so an unchanged time
        // shows it was not rewritten, not merely rewritten with the same bytes.
        const auto index_time_before = fs::last_write_time(data.path / "Content" / "index.json");

        REQUIRE(cmd_content({"update", pack.path.string(), "--plugin", plugin, "--root",
                             data.path.string(), "--yes"}) == 1);
        REQUIRE(read_file(installed / "presets" / "init.json") == preset_before);
        REQUIRE(read_file(installed / "pulp.package.json") == manifest_before);
        REQUIRE(read_file(data.path / "Content" / "index.json") == index_before);
        const bool index_time_unchanged =
            fs::last_write_time(data.path / "Content" / "index.json") == index_time_before;
        REQUIRE(index_time_unchanged);
        std::vector<std::string> siblings;
        for (const auto& entry : fs::directory_iterator(plugin_dir))
            siblings.push_back(entry.path().filename().string());
        REQUIRE(siblings == std::vector<std::string>{"0.1.0"});
    }

    SECTION("a fresh data root gets no Content directory or index") {
        REQUIRE(cmd_content({"update", pack.path.string(), "--plugin", plugin, "--root",
                             data.path.string(), "--yes"}) == 1);
        REQUIRE_FALSE(fs::exists(data.path / "Content"));
        REQUIRE(fs::is_empty(data.path));
    }
}

namespace {
// Clears the content-copy test seam however the test case exits.
struct AfterScanHook {
    explicit AfterScanHook(std::function<void()> hook) {
        pulp::state::set_content_copy_after_scan_for_testing(std::move(hook));
    }
    ~AfterScanHook() {
        pulp::state::set_content_copy_after_scan_for_testing({});
    }
};

const std::string kFixturePlugin = "dev.pulp.fixtures.content-target";
const std::string kFixturePackId = "dev.pulp.fixtures.basic-content-pack";

fs::path copy_fixture_pack(const fs::path& to) {
    fs::create_directories(to);
    fs::copy(repo_root() / "fixtures/packages/basic-content-pack", to,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    return to;
}

fs::path staging_dir(const fs::path& data_root) {
    return data_root / "Content" / kFixturePlugin / ".pulp-content-staging";
}

// Marks the central-directory entry `name` as a directory by its DOS attribute
// alone (no trailing slash), the form `safe_rel_path` admits and the
// extractors skip.
void mark_zip_entry_as_directory(const fs::path& archive, const std::string& name) {
    std::string bytes;
    {
        std::ifstream in(archive, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    bool marked = false;
    for (std::size_t at = bytes.find("PK\x01\x02"); at != std::string::npos;
         at = bytes.find("PK\x01\x02", at + 4)) {
        if (at + 46 > bytes.size())
            break;
        const auto u16 = [&](std::size_t off) {
            return static_cast<std::size_t>(static_cast<unsigned char>(bytes[at + off])) |
                   (static_cast<std::size_t>(static_cast<unsigned char>(bytes[at + off + 1])) << 8);
        };
        const auto name_len = u16(28);
        if (bytes.compare(at + 46, name_len, name) == 0 && name_len == name.size()) {
            bytes[at + 38] = static_cast<char>(bytes[at + 38] | 0x10);
            marked = true;
        }
    }
    REQUIRE(marked);
    std::ofstream out(archive, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// Packs the fixture into `archive` with one more payload entry, `extra`, that
// files.sha256.json lists with its own correct digest.
void write_fixture_archive_with(const fs::path& archive, const std::string& extra,
                                const std::string& extra_body,
                                const std::vector<std::string>& directory_entries = {},
                                const std::string* manifest_override = nullptr) {
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    mz_zip_archive zip{};
    REQUIRE(mz_zip_writer_init_file(&zip, archive.string().c_str(), 0));
    std::vector<std::pair<std::string, std::string>> hashes;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(fixture, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (!it->is_regular_file(ec))
            continue;
        const auto rel = fs::relative(it->path(), fixture, ec).generic_string();
        const auto body = manifest_override && rel == "pulp.package.json" ? *manifest_override
                                                                          : read_file(it->path());
        REQUIRE(mz_zip_writer_add_mem(&zip, rel.c_str(), body.data(), body.size(),
                                      MZ_DEFAULT_COMPRESSION));
        hashes.push_back({rel, "sha256-" + pulp::runtime::sha256_hex(body)});
    }
    if (!extra.empty()) {
        REQUIRE(mz_zip_writer_add_mem(&zip, extra.c_str(), extra_body.data(), extra_body.size(),
                                      MZ_DEFAULT_COMPRESSION));
        hashes.push_back({extra, "sha256-" + pulp::runtime::sha256_hex(extra_body)});
    }
    // Directory entries are not payload, so they are not hashed.
    for (const auto& dir : directory_entries)
        REQUIRE(mz_zip_writer_add_mem(&zip, dir.c_str(), nullptr, 0, MZ_NO_COMPRESSION));
    std::sort(hashes.begin(), hashes.end());
    std::string sha_manifest = "{\n  \"schema\": \"pulp-files-sha256-v1\",\n  \"files\": {";
    for (std::size_t i = 0; i < hashes.size(); ++i) {
        sha_manifest += i == 0 ? "\n" : ",\n";
        sha_manifest += "    \"" + hashes[i].first + "\": \"" + hashes[i].second + "\"";
    }
    sha_manifest += "\n  }\n}\n";
    REQUIRE(mz_zip_writer_add_mem(&zip, "files.sha256.json", sha_manifest.data(),
                                  sha_manifest.size(), MZ_DEFAULT_COMPRESSION));
    REQUIRE(mz_zip_writer_finalize_archive(&zip));
    mz_zip_writer_end(&zip);
    for (const auto& dir : directory_entries)
        mark_zip_entry_as_directory(archive, dir);
}

// Whether `dir`'s volume tells file names apart by letter case.
bool case_sensitive_volume(const fs::path& dir) {
    fs::create_directories(dir);
    const auto probe = dir / "case-probe";
    write_file(probe, "x");
    std::error_code ec;
    const bool sensitive = !fs::exists(dir / "CASE-PROBE", ec);
    fs::remove(probe, ec);
    return sensitive;
}
} // namespace

TEST_CASE("pulp content install publishes only the pack it validated", "[cli][content][security]") {
    // The manifest is read once, into the stage, and only the staged copy is
    // validated and published: a change to the source after that read never
    // reaches the install.
    TempDir data;
    TempDir pack;
    copy_fixture_pack(pack.path);
    const auto manifest = pack.path / "pulp.package.json";
    const auto original = read_file(manifest);
    {
        AfterScanHook hook([&] { std::ofstream(manifest, std::ios::app) << "\n"; });
        REQUIRE(cmd_content({"install", pack.path.string(), "--plugin", kFixturePlugin, "--root",
                             data.path.string(), "--yes"}) == 0);
    }
    const auto installed =
        data.path / "Content" / kFixturePlugin / kFixturePackId / "0.1.0" / "pulp.package.json";
    REQUIRE(read_file(installed) == original);
    REQUIRE(read_file(manifest) != original);
    REQUIRE_FALSE(fs::exists(staging_dir(data.path)));
}

TEST_CASE("pulp content install reads a directory pack through the root it opened",
          "[cli][content][security]") {
    // After the input was opened, its root is replaced by another directory
    // with the same manifest bytes and a different export. The install reads
    // through the root it opened, so it installs the original export.
    TempDir tmp;
    TempDir data;
    const auto input = copy_fixture_pack(tmp.path / "input");
    const auto original_preset = read_file(input / "presets" / "init.json");
    const auto swapped = copy_fixture_pack(tmp.path / "swapped");
    write_file(swapped / "presets" / "init.json", "{\"name\":\"SWAPPED\"}\n");
    REQUIRE(read_file(swapped / "pulp.package.json") == read_file(input / "pulp.package.json"));
    pulp::state::set_content_input_checked_hook_for_testing([&] {
        fs::rename(input, tmp.path / "moved-away");
        fs::rename(swapped, input);
    });
    const int rc = cmd_content({"install", input.string(), "--plugin", kFixturePlugin, "--root",
                                data.path.string(), "--yes"});
    pulp::state::set_content_input_checked_hook_for_testing({});
    REQUIRE(rc == 0);
    REQUIRE(read_file(data.path / "Content" / kFixturePlugin / kFixturePackId / "0.1.0" /
                      "presets" / "init.json") == original_preset);
    REQUIRE_FALSE(fs::exists(staging_dir(data.path)));
}

TEST_CASE("pulp content installs the archive bytes it validated", "[cli][content][security]") {
    // The archive is replaced after validation by one with the same manifest
    // and a different payload. Only the private snapshot that was validated
    // is extracted, so the replacement never reaches the install.
    TempDir tmp;
    TempDir data;
    const auto archive = tmp.path / "pack.pulpcontent";
    const auto altered_source = copy_fixture_pack(tmp.path / "altered");
    write_file(altered_source / "presets" / "init.json", "{\"name\":\"ALTERED\"}\n");
    const auto altered = tmp.path / "altered.pulpcontent";
    REQUIRE(pulp::cli::kit::cmd_kit(
                {"pack", (repo_root() / "fixtures/packages/basic-content-pack").string(),
                 "--output", archive.string(), "--json"}) == 0);
    REQUIRE(pulp::cli::kit::cmd_kit(
                {"pack", altered_source.string(), "--output", altered.string(), "--json"}) == 0);
    {
        AfterScanHook hook(
            [&] { fs::copy_file(altered, archive, fs::copy_options::overwrite_existing); });
        REQUIRE(cmd_content({"install", archive.string(), "--plugin", kFixturePlugin, "--root",
                             data.path.string(), "--yes"}) == 0);
    }
    const auto installed =
        data.path / "Content" / kFixturePlugin / kFixturePackId / "0.1.0" / "presets" / "init.json";
    REQUIRE(read_file(installed) ==
            read_file(repo_root() / "fixtures/packages/basic-content-pack/presets/init.json"));
    REQUIRE_FALSE(fs::exists(staging_dir(data.path)));
}

#ifndef _WIN32
TEST_CASE("pulp content stages in a private directory it creates itself",
          "[cli][content][security]") {
    TempDir data;
    TempDir pack;
    TempDir outside;
    copy_fixture_pack(pack.path);
    const auto staging_parent = staging_dir(data.path);
    const auto installed = data.path / "Content" / kFixturePlugin / kFixturePackId;

    SECTION("an entry already in the staging directory is neither reused nor removed") {
        fs::create_directories(staging_parent);
        fs::permissions(staging_parent, fs::perms::owner_all, fs::perm_options::replace);
        write_file(staging_parent / "stage-AAAAAA" / "sentinel.txt", "left alone\n");
        REQUIRE(cmd_content({"install", pack.path.string(), "--plugin", kFixturePlugin, "--root",
                             data.path.string(), "--yes"}) == 0);
        REQUIRE(cmd_content({"update", pack.path.string(), "--plugin", kFixturePlugin, "--root",
                             data.path.string(), "--yes"}) == 0);
        REQUIRE(read_file(staging_parent / "stage-AAAAAA" / "sentinel.txt") == "left alone\n");
        std::vector<std::string> entries;
        for (const auto& entry : fs::directory_iterator(staging_parent))
            entries.push_back(entry.path().filename().string());
        REQUIRE(entries == std::vector<std::string>{"stage-AAAAAA"});
    }

    SECTION("a staging directory others can write is refused") {
        fs::create_directories(staging_parent);
        fs::permissions(staging_parent, fs::perms::all, fs::perm_options::replace);
        REQUIRE(cmd_content({"install", pack.path.string(), "--plugin", kFixturePlugin, "--root",
                             data.path.string(), "--yes"}) == 1);
        REQUIRE(fs::is_empty(staging_parent));
        REQUIRE_FALSE(fs::exists(installed));
    }

    SECTION("a staging directory that is a symlink is refused") {
        fs::create_directories(staging_parent.parent_path());
        fs::create_directory_symlink(outside.path, staging_parent);
        REQUIRE(cmd_content({"install", pack.path.string(), "--plugin", kFixturePlugin, "--root",
                             data.path.string(), "--yes"}) == 1);
        REQUIRE(fs::is_empty(outside.path));
        REQUIRE_FALSE(fs::exists(installed));
    }
}

TEST_CASE("pulp content install checks an archive without the shared temp directory",
          "[cli][content][security]") {
    // An integrity check whose files sit in a shared directory such as
    // $TMPDIR, followed by an install, could be tampered with between the
    // two. The archive's payload is extracted and checked inside the private
    // stage, so an unusable $TMPDIR does not matter.
    TempDir tmp;
    TempDir data;
    const auto archive = tmp.path / "pack.pulpcontent";
    REQUIRE(pulp::cli::kit::cmd_kit(
                {"pack", (repo_root() / "fixtures/packages/basic-content-pack").string(),
                 "--output", archive.string(), "--json"}) == 0);
    const auto shared = tmp.path / "shared-tmp";
    fs::create_directories(shared);
    fs::permissions(shared, fs::perms::owner_read | fs::perms::owner_exec,
                    fs::perm_options::replace);
    const char* old_tmpdir = std::getenv("TMPDIR");
    const std::string saved = old_tmpdir ? old_tmpdir : "";
    ::setenv("TMPDIR", shared.c_str(), 1);
    const int rc = cmd_content({"install", archive.string(), "--plugin", kFixturePlugin, "--root",
                                data.path.string(), "--yes"});
    if (old_tmpdir)
        ::setenv("TMPDIR", saved.c_str(), 1);
    else
        ::unsetenv("TMPDIR");
    fs::permissions(shared, fs::perms::owner_all, fs::perm_options::replace);
    REQUIRE(rc == 0);
    REQUIRE(fs::exists(data.path / "Content" / kFixturePlugin / kFixturePackId / "0.1.0" /
                       "sample-banks" / "basic.bank.json"));
    REQUIRE(fs::is_empty(shared));
}

TEST_CASE("pulp content install never reads an archive swapped in for a directory",
          "[cli][content][security]") {
    // The path is a directory pack when it is opened and an unreadable archive
    // afterwards. The install reads only through the directory it opened, so
    // the archive is never opened (it could not be: it has no read permission)
    // and the directory's own bytes are installed.
    TempDir tmp;
    TempDir data;
    const auto archive = tmp.path / "pack-archive.pulpcontent";
    REQUIRE(pulp::cli::kit::cmd_kit(
                {"pack", (repo_root() / "fixtures/packages/basic-content-pack").string(),
                 "--output", archive.string(), "--json"}) == 0);
    const auto input = copy_fixture_pack(tmp.path / "input.pulpcontent");
    REQUIRE(fs::is_directory(input));
    write_file(input / "presets" / "init.json", "{\"name\":\"FROM-DIRECTORY\"}\n");
    pulp::state::set_content_input_checked_hook_for_testing([&] {
        fs::rename(input, tmp.path / "moved-away");
        fs::copy_file(archive, input);
        fs::permissions(input, fs::perms::none, fs::perm_options::replace);
    });
    const int rc = cmd_content({"install", input.string(), "--plugin", kFixturePlugin, "--root",
                                data.path.string(), "--yes"});
    pulp::state::set_content_input_checked_hook_for_testing({});
    fs::permissions(input, fs::perms::owner_all, fs::perm_options::replace);
    REQUIRE(rc == 0);
    REQUIRE(read_file(data.path / "Content" / kFixturePlugin / kFixturePackId / "0.1.0" /
                      "presets" / "init.json") == "{\"name\":\"FROM-DIRECTORY\"}\n");

    // A missing archive is refused, not passed on to be read in place.
    REQUIRE(cmd_content({"install", (tmp.path / "missing.pulpcontent").string(), "--plugin",
                         kFixturePlugin, "--root", data.path.string(), "--yes"}) == 1);
}

TEST_CASE("pulp content refuses an archive with two entries for one path",
          "[cli][content][security]") {
    // Digests are checked by entry name and entries extracted by index: a
    // second entry under a name the digest list covers would be extracted over
    // the checked one without its own check.
    TempDir tmp;
    TempDir data;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    const auto archive = tmp.path / "duplicate.pulpcontent";
    mz_zip_archive zip{};
    REQUIRE(mz_zip_writer_init_file(&zip, archive.string().c_str(), 0));
    std::vector<std::pair<std::string, std::string>> hashes;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(fixture, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (!it->is_regular_file(ec))
            continue;
        const auto rel = fs::relative(it->path(), fixture, ec).generic_string();
        const auto body = read_file(it->path());
        REQUIRE(mz_zip_writer_add_mem(&zip, rel.c_str(), body.data(), body.size(),
                                      MZ_DEFAULT_COMPRESSION));
        hashes.push_back({rel, "sha256-" + pulp::runtime::sha256_hex(body)});
    }
    const std::string altered = "{\"name\":\"UNCHECKED\"}\n";
    REQUIRE(mz_zip_writer_add_mem(&zip, "presets/init.json", altered.data(), altered.size(),
                                  MZ_DEFAULT_COMPRESSION));
    std::sort(hashes.begin(), hashes.end());
    std::string sha_manifest = "{\n  \"schema\": \"pulp-files-sha256-v1\",\n  \"files\": {";
    for (std::size_t i = 0; i < hashes.size(); ++i) {
        sha_manifest += i == 0 ? "\n" : ",\n";
        sha_manifest += "    \"" + hashes[i].first + "\": \"" + hashes[i].second + "\"";
    }
    sha_manifest += "\n  }\n}\n";
    REQUIRE(mz_zip_writer_add_mem(&zip, "files.sha256.json", sha_manifest.data(),
                                  sha_manifest.size(), MZ_DEFAULT_COMPRESSION));
    REQUIRE(mz_zip_writer_finalize_archive(&zip));
    mz_zip_writer_end(&zip);

    REQUIRE(cmd_content({"install", archive.string(), "--plugin", kFixturePlugin, "--root",
                         data.path.string(), "--yes"}) == 1);
    REQUIRE_FALSE(fs::exists(data.path / "Content" / kFixturePlugin / kFixturePackId));
}

TEST_CASE("pulp content refuses archive entries the destination folds into one file",
          "[cli][content][security]") {
    // `presets/INIT.json` is a distinct name with its own correct digest, but
    // a case-insensitive volume writes it over `presets/init.json`, replacing
    // checked bytes. Each entry is created exclusively, so the second one is
    // refused instead.
    TempDir tmp;
    TempDir data;
    if (case_sensitive_volume(data.path / "probe"))
        SKIP("the data root's volume is case-sensitive, so these names cannot collide here");
    fs::remove_all(data.path / "probe");
    const auto archive = tmp.path / "folded.pulpcontent";
    write_fixture_archive_with(archive, "presets/INIT.json", "{\"name\":\"FOLDED\"}\n");
    int exit_code = -1;
    const auto err = capture_stderr_for(
        [&] {
            return cmd_content({"install", archive.string(), "--plugin", kFixturePlugin, "--root",
                                data.path.string(), "--yes"});
        },
        exit_code);
    REQUIRE(exit_code == 1);
    // Names that differ only in ASCII case are refused from the entry list;
    // exclusive creation still refuses any other folding a volume does.
    REQUIRE(err.find("more than one entry extracts to `presets/INIT.json`") != std::string::npos);
    REQUIRE_FALSE(fs::exists(data.path / "Content" / kFixturePlugin / kFixturePackId));
}

TEST_CASE("pulp content reserves the installer namespace in any letter case",
          "[cli][content][security]") {
    // On a case-insensitive volume `.Pulp-Content-Staging` is the staging
    // directory, so a plugin or package id spelled that way is refused like the
    // lower-case name; other dot-prefixed ids stay valid.
    CHECK(pulp::state::is_reserved_content_name(".pulp-content-staging"));
    CHECK(pulp::state::is_reserved_content_name(".Pulp-Content-Staging"));
    CHECK(pulp::state::is_reserved_content_name(".PULP-CONTENT-update-backup-x"));
    CHECK_FALSE(pulp::state::is_reserved_content_name(".legacy-plugin"));
    CHECK_FALSE(pulp::state::is_reserved_content_name(".pulp-contents"));
    CHECK_FALSE(pulp::state::is_reserved_content_name("pulp-content-staging"));

    TempDir data;
    TempDir pack;
    copy_fixture_pack(pack.path);
    REQUIRE(cmd_content({"install", pack.path.string(), "--plugin", ".Pulp-Content-Staging",
                         "--root", data.path.string(), "--yes"}) == 1);
    auto manifest = read_file(pack.path / "pulp.package.json");
    const auto at = manifest.find(kFixturePackId);
    REQUIRE(at != std::string::npos);
    manifest.replace(at, kFixturePackId.size(), ".Pulp-Content-Staging");
    write_file(pack.path / "pulp.package.json", manifest);
    REQUIRE(cmd_content({"install", pack.path.string(), "--plugin", kFixturePlugin, "--root",
                         data.path.string(), "--yes"}) == 1);
    REQUIRE_FALSE(fs::exists(data.path / "Content" / kFixturePlugin / ".Pulp-Content-Staging"));
    REQUIRE_FALSE(fs::exists(staging_dir(data.path)));
}

TEST_CASE("pulp content leaves a fresh data root as it was when the index write fails",
          "[cli][content][security]") {
    // The pack is published, then the index write fails. The install removes
    // the version and every directory it created for it, so the data root is
    // empty again rather than holding empty package directories.
    TempDir data;
    TempDir pack;
    copy_fixture_pack(pack.path);
    REQUIRE(fs::is_empty(data.path));
    pulp::state::set_content_index_write_fault_for_testing(true);
    const int rc = cmd_content({"install", pack.path.string(), "--plugin", kFixturePlugin, "--root",
                                data.path.string(), "--yes"});
    pulp::state::set_content_index_write_fault_for_testing(false);
    REQUIRE(rc == 1);
    std::vector<std::string> left;
    for (const auto& entry : fs::recursive_directory_iterator(data.path))
        left.push_back(entry.path().lexically_relative(data.path).generic_string());
    INFO(left.size());
    REQUIRE(left.empty());
}

#ifndef _WIN32
TEST_CASE("pulp content refuses a FIFO in a directory pack", "[cli][content][security]") {
    // A FIFO, socket or device is not content: one beneath a declared
    // directory export, or a declared export that is one, refuses the pack.
    TempDir data;
    SECTION("beneath a declared directory export") {
        TempDir pack;
        copy_fixture_pack(pack.path);
        REQUIRE(::mkfifo((pack.path / "presets" / "pipe").c_str(), 0600) == 0);
        int exit_code = -1;
        const auto err = capture_stderr_for(
            [&] {
                return cmd_content({"install", pack.path.string(), "--plugin", kFixturePlugin,
                                    "--root", data.path.string(), "--yes"});
            },
            exit_code);
        REQUIRE(exit_code == 1);
        REQUIRE(err.find("`presets/pipe` is a FIFO, socket or device") != std::string::npos);
        REQUIRE_FALSE(fs::exists(data.path / "Content" / kFixturePlugin / kFixturePackId));
    }
    SECTION("as a declared export") {
        TempDir pack;
        copy_fixture_pack(pack.path);
        fs::remove_all(pack.path / "presets");
        REQUIRE(::mkfifo((pack.path / "presets").c_str(), 0600) == 0);
        int exit_code = -1;
        const auto err = capture_stderr_for(
            [&] {
                return cmd_content({"install", pack.path.string(), "--plugin", kFixturePlugin,
                                    "--root", data.path.string(), "--yes"});
            },
            exit_code);
        REQUIRE(exit_code == 1);
        REQUIRE(err.find("`presets` is a FIFO, socket or device") != std::string::npos);
        REQUIRE_FALSE(fs::exists(data.path / "Content" / kFixturePlugin / kFixturePackId));
    }
    SECTION("control: the same pack without the FIFO installs") {
        TempDir pack;
        copy_fixture_pack(pack.path);
        REQUIRE(cmd_content({"install", pack.path.string(), "--plugin", kFixturePlugin, "--root",
                             data.path.string(), "--yes"}) == 0);
    }
}
#endif

TEST_CASE("pulp content keeps the previous index when writing a new one fails",
          "[cli][content][security]") {
    // The write fails after it has started (the file-size limit is hit part
    // way through). The index is replaced atomically, so the previous one is
    // still whole.
    TempDir data;
    TempDir pack;
    copy_fixture_pack(pack.path);
    REQUIRE(cmd_content({"install", pack.path.string(), "--plugin", kFixturePlugin, "--root",
                         data.path.string(), "--yes"}) == 0);
    const auto index = data.path / "Content" / "index.json";
    const auto before = read_file(index);
    REQUIRE(before.size() > 64);

    struct rlimit old_limit{};
    REQUIRE(::getrlimit(RLIMIT_FSIZE, &old_limit) == 0);
    const auto old_handler = ::signal(SIGXFSZ, SIG_IGN);
    struct rlimit small = old_limit;
    small.rlim_cur = 32;
    REQUIRE(::setrlimit(RLIMIT_FSIZE, &small) == 0);
    const int rc = cmd_content({"rescan", "--root", data.path.string()});
    ::setrlimit(RLIMIT_FSIZE, &old_limit);
    ::signal(SIGXFSZ, old_handler);

    REQUIRE(rc == 1);
    REQUIRE(read_file(index) == before);
    for (const auto& entry : fs::directory_iterator(index.parent_path()))
        CHECK(entry.path().filename().string().find(".tmp-") == std::string::npos);
}

TEST_CASE("pulp content keeps dot-prefixed plugin ids outside the installer namespace",
          "[cli][content]") {
    // Only `.pulp-content-*` is reserved. An existing install under another
    // dot-prefixed plugin id stays reachable for reveal and remove.
    TempDir data;
    TempDir pack;
    copy_fixture_pack(pack.path);
    const std::string legacy = ".legacy-plugin";
    REQUIRE(cmd_content({"install", pack.path.string(), "--plugin", legacy, "--root",
                         data.path.string(), "--yes"}) == 0);
    int exit_code = -1;
    capture_stdout_for(
        [&] {
            return cmd_content(
                {"reveal", kFixturePackId, "--plugin", legacy, "--root", data.path.string()});
        },
        exit_code);
    REQUIRE(exit_code == 0);
    REQUIRE(cmd_content({"remove", kFixturePackId, "--plugin", legacy, "--root", data.path.string(),
                         "--yes"}) == 0);
    REQUIRE_FALSE(fs::exists(data.path / "Content" / legacy / kFixturePackId));
    // The installer's own namespace is refused.
    REQUIRE(cmd_content({"install", pack.path.string(), "--plugin", ".pulp-content-staging",
                         "--root", data.path.string(), "--yes"}) == 1);
}

TEST_CASE("pulp content never lists or indexes a stage", "[cli][content][security]") {
    // A stage holds a complete, valid pack until it is published, directly
    // under the plugin's Content directory; every reader skips it.
    TempDir data;
    TempDir pack;
    copy_fixture_pack(pack.path);
    copy_fixture_pack(staging_dir(data.path) / "stage-inflight");
    REQUIRE(cmd_content({"rescan", "--root", data.path.string()}) == 0);
    int exit_code = -1;
    const auto listed = capture_stdout_for(
        [&] { return cmd_content({"list", "--json", "--root", data.path.string()}); }, exit_code);
    REQUIRE(exit_code == 0);
    REQUIRE(listed.find(kFixturePackId) == std::string::npos);
    REQUIRE(read_file(data.path / "Content" / "index.json").find(kFixturePackId) ==
            std::string::npos);
    // Control: once installed, the same pack is listed.
    REQUIRE(cmd_content({"install", pack.path.string(), "--plugin", kFixturePlugin, "--root",
                         data.path.string(), "--yes"}) == 0);
    const auto after = capture_stdout_for(
        [&] { return cmd_content({"list", "--json", "--root", data.path.string()}); }, exit_code);
    REQUIRE(after.find(kFixturePackId) != std::string::npos);
}

TEST_CASE("pulp content refuses an unwritable plugin directory and writes nothing",
          "[cli][content][security]") {
    TempDir data;
    TempDir pack;
    copy_fixture_pack(pack.path);
    const auto plugin_dir = data.path / "Content" / kFixturePlugin;
    fs::create_directories(plugin_dir);
    fs::permissions(plugin_dir, fs::perms::owner_read | fs::perms::owner_exec);
    const int rc = cmd_content({"install", pack.path.string(), "--plugin", kFixturePlugin, "--root",
                                data.path.string(), "--yes"});
    fs::permissions(plugin_dir, fs::perms::owner_all);
    REQUIRE(rc == 1);
    REQUIRE(fs::is_empty(plugin_dir));
}

TEST_CASE("pulp content never publishes over a destination it did not create",
          "[cli][content][security]") {
    // Something else creates the destination while this install is staged.
    // The exclusive rename refuses even an empty directory, which a plain
    // rename would silently replace; the other destination survives and a
    // fresh root gets no index.
    TempDir data;
    TempDir pack;
    copy_fixture_pack(pack.path);
    const auto dest = data.path / "Content" / kFixturePlugin / kFixturePackId / "0.1.0";
    {
        AfterScanHook hook([&] { fs::create_directories(dest); });
        REQUIRE(cmd_content({"install", pack.path.string(), "--plugin", kFixturePlugin, "--root",
                             data.path.string(), "--yes"}) == 1);
    }
    REQUIRE(fs::is_directory(dest));
    REQUIRE(fs::is_empty(dest));
    REQUIRE_FALSE(fs::exists(data.path / "Content" / "index.json"));
    REQUIRE_FALSE(fs::exists(staging_dir(data.path)));
}

TEST_CASE("pulp content update restores the previous version and leaves the index",
          "[cli][content][security]") {
    // The index cannot be written after the new version was published: the
    // update removes only what it published, puts back the version it moved
    // aside, and does not touch the index again.
    TempDir data;
    TempDir pack;
    copy_fixture_pack(pack.path);
    REQUIRE(cmd_content({"install", pack.path.string(), "--plugin", kFixturePlugin, "--root",
                         data.path.string(), "--yes"}) == 0);
    const auto installed = data.path / "Content" / kFixturePlugin / kFixturePackId / "0.1.0";
    write_file(installed / "presets" / "init.json", "{\"name\":\"previous\"}\n");
    const auto index = data.path / "Content" / "index.json";
    fs::remove(index);
    fs::create_directories(index / "blocker");
    REQUIRE(cmd_content({"update", pack.path.string(), "--plugin", kFixturePlugin, "--root",
                         data.path.string(), "--yes"}) == 1);
    REQUIRE(read_file(installed / "presets" / "init.json") == "{\"name\":\"previous\"}\n");
    REQUIRE(fs::is_directory(index / "blocker"));
    std::vector<std::string> versions;
    for (const auto& entry : fs::directory_iterator(installed.parent_path()))
        versions.push_back(entry.path().filename().string());
    REQUIRE(versions == std::vector<std::string>{"0.1.0"});
}

TEST_CASE("pulp content keeps a private file private and honours the umask",
          "[cli][content][security]") {
    TempDir data;
    TempDir pack;
    copy_fixture_pack(pack.path);
    const auto preset = pack.path / "presets" / "init.json";
    const auto theme = pack.path / "themes";
    fs::permissions(preset, fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace);
    fs::path setuid_file;
    for (const auto& entry : fs::directory_iterator(theme))
        if (entry.is_regular_file())
            setuid_file = entry.path();
    REQUIRE_FALSE(setuid_file.empty());
    REQUIRE(::chmod(setuid_file.c_str(), 04644) == 0);

    const mode_t old_mask = ::umask(077);
    const int rc = cmd_content({"install", pack.path.string(), "--plugin", kFixturePlugin, "--root",
                                data.path.string(), "--yes"});
    ::umask(old_mask);
    REQUIRE(rc == 0);
    const auto installed = data.path / "Content" / kFixturePlugin / kFixturePackId / "0.1.0";
    auto mode_of = [](const fs::path& p) {
        struct stat st{};
        REQUIRE(::stat(p.c_str(), &st) == 0);
        return st.st_mode & 07777;
    };
    CHECK(mode_of(installed / "presets" / "init.json") == 0600);
    CHECK(mode_of(installed / "themes" / setuid_file.filename()) == 0644);
    CHECK(mode_of(installed) == 0700);
}
#endif

TEST_CASE("pulp content rescan rebuilds the content index without touching packs",
          "[cli][content]") {
    TempDir data;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    const std::string plugin = "dev.pulp.fixtures.content-target";
    const std::string pack_id = "dev.pulp.fixtures.basic-content-pack";

    REQUIRE(cmd_content({"install", fixture.string(), "--plugin", plugin,
                         "--root", data.path.string(), "--yes"}) == 0);

    const auto installed = data.path / "Content" / plugin / pack_id / "0.1.0";
    const auto index = data.path / "Content" / "index.json";
    REQUIRE(fs::exists(installed / "pulp.package.json"));
    fs::remove(index);
    REQUIRE_FALSE(fs::exists(index));

    REQUIRE(cmd_content({"rescan", "--root", data.path.string(), "--json"}) == 0);
    REQUIRE(fs::exists(index));
    const auto index_text = read_file(index);
    REQUIRE(index_text.find(pack_id) != std::string::npos);
    REQUIRE(index_text.find("sha256-" + pulp::runtime::sha256_hex(read_file(installed / "pulp.package.json")))
            != std::string::npos);
    REQUIRE(index_text.find("Content/" + plugin + "/" + pack_id + "/0.1.0") != std::string::npos);
    REQUIRE(fs::exists(installed / "presets" / "init.json"));
    REQUIRE(fs::exists(installed / "samples" / "kick.wav"));
    REQUIRE(fs::exists(installed / "sample-banks" / "basic.bank.json"));
    REQUIRE(fs::exists(installed / "wavetables" / "sine.wavetable.json"));
}

TEST_CASE("pulp content validates and installs a packed .pulpcontent archive",
          "[cli][content]") {
    TempDir tmp;
    TempDir data;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    const auto archive = tmp.path / "basic-content-pack.pulpcontent";
    const std::string plugin = "dev.pulp.fixtures.content-target";

    REQUIRE(pulp::cli::kit::cmd_kit({"pack", fixture.string(), "--output", archive.string(), "--json"}) == 0);
    REQUIRE(fs::exists(archive));
    REQUIRE(cmd_content({"validate", archive.string(), "--json"}) == 0);
    REQUIRE(cmd_content({"install", archive.string(), "--plugin", plugin,
                         "--root", data.path.string(), "--yes"}) == 0);
    REQUIRE(fs::exists(data.path / "Content" / plugin /
                       "dev.pulp.fixtures.basic-content-pack" / "0.1.0" /
                       "files.sha256.json"));
    REQUIRE(fs::exists(data.path / "Content" / plugin /
                       "dev.pulp.fixtures.basic-content-pack" / "0.1.0" /
                       "samples" / "kick.wav"));
    REQUIRE(fs::exists(data.path / "Content" / plugin /
                       "dev.pulp.fixtures.basic-content-pack" / "0.1.0" /
                       "sample-banks" / "basic.bank.json"));
    REQUIRE(fs::exists(data.path / "Content" / plugin /
                       "dev.pulp.fixtures.basic-content-pack" / "0.1.0" /
                       "wavetables" / "sine.wavetable.json"));
}

TEST_CASE("pulp content rejects archives without files.sha256 manifests",
          "[cli][content][security]") {
    TempDir tmp;
    TempDir data;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    const auto archive = write_archive_without_hashes(tmp.path / "no-hashes.pulpcontent",
                                                      fixture);
    const std::string plugin = "dev.pulp.fixtures.content-target";

    int exit_code = -1;
    const auto output = capture_stdout_for([&] {
        return cmd_content({"validate", archive.string(), "--json"});
    }, exit_code);
    REQUIRE(exit_code == 1);
    REQUIRE(output.find("sha256: missing files.sha256.json") != std::string::npos);

    REQUIRE(cmd_content({"install", archive.string(), "--plugin", plugin,
                         "--root", data.path.string(), "--yes"}) == 1);
    REQUIRE_FALSE(fs::exists(data.path / "Content"));
}

TEST_CASE("pulp content rejects archives with unlisted payload files",
          "[cli][content][security]") {
    TempDir tmp;
    TempDir data;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    const auto archive = write_archive_with_unlisted_payload(
        tmp.path / "unlisted-payload.pulpcontent", fixture);
    const std::string plugin = "dev.pulp.fixtures.content-target";

    int exit_code = -1;
    const auto output = capture_stdout_for([&] {
        return cmd_content({"validate", archive.string(), "--json"});
    }, exit_code);
    REQUIRE(exit_code == 1);
    REQUIRE(output.find("sha256: unlisted archived file `extras/unlisted.txt`") != std::string::npos);

    REQUIRE(cmd_content({"install", archive.string(), "--plugin", plugin,
                         "--root", data.path.string(), "--yes"}) == 1);
    REQUIRE_FALSE(fs::exists(data.path / "Content"));
}

TEST_CASE("pulp content validation catches missing sample and wavetable exports",
          "[cli][content]") {
    TempDir pack;
    write_file(pack.path / "pulp.package.json", R"json({
  "schema": "pulp-package-v1",
  "id": "dev.pulp.tests.missing-rich-content",
  "name": "Missing Rich Content",
  "version": "0.1.0",
  "license": "MIT",
  "licenses": {
    "samples": "MIT",
    "wavetables": "MIT"
  },
  "kind": ["content-pack"],
  "capabilities": ["content.samples.v1", "content.wavetables.v1"],
  "exports": {
    "samples": ["samples"],
    "wavetables": ["wavetables"]
  },
  "dependencies": {"pulp": [], "packages": []},
  "validation": {},
  "authoring": {
    "createdBy": {"type": "human", "name": "Pulp Tests"},
    "humanReview": {"reviewed": true, "reviewer": "Pulp Tests"}
  }
})json");

    REQUIRE(cmd_content({"validate", pack.path.string(), "--json"}) == 1);
}

TEST_CASE("pulp content validation rejects malformed exported sample banks",
          "[cli][content][sample-bank]") {
    TempDir pack;
    const auto fixture = repo_root() / "fixtures/packages/basic-content-pack";
    fs::copy(fixture, pack.path,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    write_file(
        pack.path / "sample-banks" / "basic.bank.json",
        R"json({"schema":"pulp.sample-bank.v1","id":"bad","name":"Bad","samples":[],"zones":[],"unexpected":true})json");

    int exit_code = -1;
    const auto output = capture_stdout_for([&] {
        return cmd_content({"validate", pack.path.string(), "--json"});
    }, exit_code);
    REQUIRE(exit_code == 1);
    REQUIRE(output.find("sample-bank:") != std::string::npos);
    REQUIRE(output.find("unknown_field") != std::string::npos);
}

TEST_CASE("pulp content installs audio referenced only by an exported sample bank",
          "[cli][content][sample-bank]") {
    TempDir pack;
    TempDir data;
    const auto audio = pack.path / "audio" / "kick.wav";
    write_file(audio, "fixture sample bytes\n");
    const auto hash = pulp::runtime::sha256_hex(read_file(audio));
    write_file(pack.path / "sample-banks" / "only.bank",
               std::string(R"json({
  "schema": "pulp.sample-bank.v1",
  "id": "only",
  "name": "Only",
  "samples": [{"id": 1, "path": "audio/kick.wav", "sha256": ")json") +
                   hash +
                   R"json("}],
  "zones": [{"sample_id": 1}]
})json");
    write_file(pack.path / "pulp.package.json", R"json({
  "schema": "pulp-package-v1",
  "id": "dev.pulp.tests.sample-bank-only",
  "name": "Sample Bank Only",
  "version": "0.1.0",
  "license": "MIT",
  "licenses": {"content": "MIT"},
  "kind": ["content-pack"],
  "capabilities": ["content.sample-banks.v1"],
  "exports": {"sampleBanks": ["sample-banks"]},
  "content": {
    "pluginIds": ["dev.pulp.tests.sample-bank-target"],
    "kinds": ["sample-banks"]
  },
  "dependencies": {"pulp": [], "packages": []},
  "validation": {},
  "authoring": {"createdBy": "human", "humanReviewed": true}
})json");

    REQUIRE(cmd_content({"install", pack.path.string(),
                         "--plugin", "dev.pulp.tests.sample-bank-target",
                         "--root", data.path.string(), "--yes"}) == 0);
    REQUIRE(fs::exists(data.path / "Content" /
                       "dev.pulp.tests.sample-bank-target" /
                       "dev.pulp.tests.sample-bank-only" / "0.1.0" /
                       "audio" / "kick.wav"));
}

TEST_CASE("pulp content validation rejects sample-bank symlink escapes",
          "[cli][content][sample-bank][security]") {
    TempDir pack;
    TempDir outside;
    const auto outside_audio = outside.path / "outside.wav";
    write_file(outside_audio, "outside sample bytes\n");
    const auto hash = pulp::runtime::sha256_hex(read_file(outside_audio));
    fs::create_directory_symlink(outside.path, pack.path / "linked-audio");
    write_file(pack.path / "sample-banks" / "escape.bank",
               std::string(R"json({
  "schema": "pulp.sample-bank.v1",
  "id": "escape",
  "name": "Escape",
  "samples": [{"id": 1, "path": "linked-audio/outside.wav", "sha256": ")json") +
                   hash +
                   R"json("}],
  "zones": [{"sample_id": 1}]
})json");
    write_file(pack.path / "pulp.package.json", R"json({
  "schema": "pulp-package-v1",
  "id": "dev.pulp.tests.sample-bank-escape",
  "name": "Sample Bank Escape",
  "version": "0.1.0",
  "license": "MIT",
  "licenses": {"content": "MIT"},
  "kind": ["content-pack"],
  "capabilities": ["content.sample-banks.v1"],
  "exports": {"sampleBanks": ["sample-banks"]},
  "content": {
    "pluginIds": ["dev.pulp.tests.sample-bank-target"],
    "kinds": ["sample-banks"]
  },
  "dependencies": {"pulp": [], "packages": []},
  "validation": {},
  "authoring": {"createdBy": "human", "humanReviewed": true}
})json");

    REQUIRE(cmd_content({"validate", pack.path.string(), "--json"}) == 1);
}

TEST_CASE("pulp content preview rejects a manifest whose string never closes",
          "[cli][content][attack-surface]") {
    // A downloaded pack manifest is attacker-controlled. An unterminated
    // string used to carry the JSON parser past the end of the manifest
    // buffer; it must now surface as an ordinary parse error.
    const std::string unterminated = R"json({"schema": "pulp-package-v1", "id": "never-closed)json";
    REQUIRE_THROWS_AS(choc::json::parse(std::string_view(unterminated)), choc::json::ParseError);

    TempDir data;
    TempDir pack;
    write_file(pack.path / "pulp.package.json", unterminated);

    ContentCapabilityManifest plugin;
    plugin.plugin_id = "dev.pulp.tests.unterminated-target";
    plugin.capabilities = {"content.presets.v1"};
    plugin.content_kinds = {"presets"};

    const auto preview = pulp::state::preview_content_pack_install(pack.path, plugin, data.path);
    REQUIRE_FALSE(preview.ok);
    REQUIRE(std::any_of(preview.issues.begin(), preview.issues.end(), [](const std::string& issue) {
        return issue.rfind("invalid-json", 0) == 0;
    }));
    REQUIRE_FALSE(fs::exists(data.path / "Content"));
}

TEST_CASE("pulp content admits an archive before reading its manifest",
          "[cli][content][security]") {
    // An oversized manifest that is not even JSON: admitted from the central
    // directory first, it is refused by size, never inflated and parsed.
    TempDir tmp;
    TempDir data;
    const auto archive = tmp.path / "big-manifest.pulpcontent";
    const std::string manifest = std::string(std::size_t{1} << 20, ' ') + "{ not json";
    write_fixture_archive_with(archive, "", "", {}, &manifest);
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"validate", archive.string(), "--max-pack-bytes", "65536"},
             {"install", archive.string(), "--plugin", kFixturePlugin, "--root", data.path.string(),
              "--yes", "--max-pack-bytes", "65536"}}) {
        DYNAMIC_SECTION(args.front()) {
            int exit_code = -1;
            std::string out;
            const auto err = capture_stderr_for(
                [&] {
                    int inner = -1;
                    out = capture_stdout_for([&] { return cmd_content(args); }, inner);
                    return inner;
                },
                exit_code);
            const auto all = out + err;
            REQUIRE(exit_code == 1);
            REQUIRE(all.find("archive-size") != std::string::npos);
            REQUIRE(all.find("pulp.package.json") != std::string::npos);
            REQUIRE(all.find("missing-field") == std::string::npos);
            REQUIRE_FALSE(fs::exists(data.path / "Content" / kFixturePlugin / kFixturePackId));
        }
    }
}

TEST_CASE("pulp content refuses a directory entry that folds onto another path",
          "[cli][content][security]") {
    // A `Presets` directory entry (marked by attribute, which the path check
    // admits) and the fixture's `presets/...` would land in one directory on a
    // case-insensitive volume; the directory entry is claimed like a file.
    TempDir tmp;
    TempDir data;
    const auto folded = tmp.path / "folded-dir.pulpcontent";
    write_fixture_archive_with(folded, "", "", {"Presets"});
    int exit_code = -1;
    std::string out;
    const auto err = capture_stderr_for(
        [&] {
            int inner = -1;
            out = capture_stdout_for(
                [&] {
                    return cmd_content({"install", folded.string(), "--plugin", kFixturePlugin,
                                        "--root", data.path.string(), "--yes"});
                },
                inner);
            return inner;
        },
        exit_code);
    REQUIRE(exit_code == 1);
    REQUIRE((out + err).find("more than one entry extracts to `Presets`") != std::string::npos);
    REQUIRE_FALSE(fs::exists(data.path / "Content" / kFixturePlugin / kFixturePackId));

    // Positive control: the same directory entry in the same case installs.
    const auto same = tmp.path / "same-dir.pulpcontent";
    write_fixture_archive_with(same, "", "", {"presets"});
    int same_exit = -1;
    const auto same_err = capture_stderr_for(
        [&] {
            return cmd_content({"install", same.string(), "--plugin", kFixturePlugin, "--root",
                                data.path.string(), "--yes"});
        },
        same_exit);
    INFO(same_err);
    REQUIRE(same_exit == 0);
}
