#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "support/unique_temp_dir.hpp"
#include <pulp/platform/child_process.hpp>
#include <pulp/ship/codesign.hpp>
#include <pulp/ship/installer.hpp>

namespace fs = std::filesystem;
using Catch::Matchers::ContainsSubstring;

namespace {

struct TempDir {
    fs::path path;

    explicit TempDir(const char* stem) {
        path = pulp::test::make_unique_temp_dir(std::string("pulp-linux-package-") + stem);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

void write_file(const fs::path& path, const std::string& body) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    REQUIRE(out.good());
    out << body;
}

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in.good());
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

pulp::platform::ProcessResult run_sh(const std::string& command) {
    return pulp::platform::exec("/bin/sh", {"-c", command}, 60000);
}

bool command_available(const std::string& command) {
    return run_sh("command -v " + command + " >/dev/null 2>&1").exit_code == 0;
}

std::string quote(const fs::path& path) {
    return "'" + path.string() + "'";
}

} // namespace

TEST_CASE("Linux packaging exposes no-op signing surface honestly",
          "[ship][linux-package]") {
    auto signing = pulp::ship::check_codesign("/tmp/missing");
    REQUIRE_FALSE(signing.is_signed);
    REQUIRE_FALSE(signing.is_valid);
    REQUIRE_FALSE(signing.is_notarized);
    REQUIRE(signing.identity.empty());
    REQUIRE(signing.team_id.empty());
    REQUIRE(signing.error.empty());

    REQUIRE_FALSE(pulp::ship::check_notarization("/tmp/missing"));
    REQUIRE_FALSE(pulp::ship::codesign("/tmp/missing", "identity", ""));
    REQUIRE_FALSE(pulp::ship::codesign("/tmp/missing", "identity", "entitlements.plist"));
    REQUIRE_FALSE(pulp::ship::notarize_submit("/tmp/missing", "apple", "team", "password").has_value());
    REQUIRE_FALSE(pulp::ship::notarize_submit_asc("/tmp/missing",
                                                  "/tmp/AuthKey_TEST.p8",
                                                  "TESTKEY123",
                                                  "12345678-1234-1234-1234-123456789abc")
                  .has_value());

    auto status = pulp::ship::notarize_check("request-id");
    REQUIRE_FALSE(status.complete);
    REQUIRE_FALSE(status.success);
    REQUIRE(status.message.empty());

    auto legacy_status = pulp::ship::notarize_check("request-id", "apple", "team", "password");
    REQUIRE_FALSE(legacy_status.complete);
    REQUIRE_FALSE(legacy_status.success);
    REQUIRE(legacy_status.message.empty());

    auto asc_status = pulp::ship::notarize_check_asc("request-id",
                                                     "/tmp/AuthKey_TEST.p8",
                                                     "TESTKEY123",
                                                     "12345678-1234-1234-1234-123456789abc");
    REQUIRE_FALSE(asc_status.complete);
    REQUIRE_FALSE(asc_status.success);
    REQUIRE(asc_status.message.empty());

    REQUIRE_FALSE(pulp::ship::notarize_staple("/tmp/missing"));
    REQUIRE(pulp::ship::list_signing_identities().empty());
    REQUIRE(pulp::ship::default_audio_entitlements().empty());
}

TEST_CASE("Linux packaging rejects macOS installer entry points",
          "[ship][linux-package]") {
    REQUIRE_FALSE(pulp::ship::create_pkg("component", "out.pkg", "com.pulp.test", "1.0.0", ""));
    REQUIRE_FALSE(pulp::ship::create_dmg("source", "out.dmg", "Volume"));

    std::vector<pulp::ship::InstallComponent> components = {
        {.path = "Plugin.vst3", .install_location = "/Library/Audio/Plug-Ins/VST3"},
    };
    REQUIRE_FALSE(pulp::ship::create_combined_pkg(components, "out.pkg",
                                                  "com.pulp.test", "1.0.0", ""));
    REQUIRE_FALSE(pulp::ship::create_combined_pkg({}, "out.pkg",
                                                  "com.pulp.test", "1.0.0", "Developer ID"));
}

TEST_CASE("Linux packaging creates tarballs with only present plugin formats",
          "[ship][linux-package]") {
    TempDir temp("tarball");
    auto build = temp.path / "build";
    write_file(build / "VST3" / "Echo.vst3" / "Contents" / "module.txt", "vst3");
    write_file(build / "CLAP" / "Echo.clap", "clap");
    write_file(build / "ignored.txt", "ignore");

    auto output = temp.path / "plugins.tar.gz";
    REQUIRE(pulp::ship::create_tar_gz("Echo", build.string(), output.string()));
    REQUIRE(fs::is_regular_file(output));
    REQUIRE(fs::file_size(output) > 0);

    auto listing = run_sh("tar tzf " + quote(output));
    REQUIRE(listing.exit_code == 0);
    REQUIRE_THAT(listing.stdout_output, ContainsSubstring("VST3/Echo.vst3/Contents/module.txt"));
    REQUIRE_THAT(listing.stdout_output, ContainsSubstring("CLAP/Echo.clap"));
    REQUIRE(listing.stdout_output.find("LV2/") == std::string::npos);
    REQUIRE(listing.stdout_output.find("ignored.txt") == std::string::npos);
}

TEST_CASE("Linux packaging tarballs hold exactly the listed bundles", "[ship][linux-package]") {
    TempDir temp("listed-tarball");
    auto build = temp.path / "build";
    write_file(build / "VST3" / "Chosen.vst3" / "Contents" / "plugin", "chosen");
    write_file(build / "VST3" / "Other.vst3" / "Contents" / "plugin", "other");
    write_file(build / "CLAP" / "Other.clap", "other-clap");

    auto output = temp.path / "listed.tar.gz";
    REQUIRE(pulp::ship::create_tar_gz("Chosen", build.string(), output.string(),
                                      {(build / "VST3" / "Chosen.vst3").string()}));
    auto listing = run_sh("tar tzf " + quote(output));
    REQUIRE(listing.exit_code == 0);
    REQUIRE_THAT(listing.stdout_output, ContainsSubstring("VST3/Chosen.vst3/Contents/plugin"));
    REQUIRE(listing.stdout_output.find("Other") == std::string::npos);

    REQUIRE_FALSE(pulp::ship::create_tar_gz("None", build.string(),
                                            (temp.path / "none.tar.gz").string(), {}));
}

TEST_CASE("Linux packaging rejects empty explicit deb bundle lists", "[ship][linux-package]") {
    if (!command_available("dpkg-deb"))
        SKIP("dpkg-deb is required to inspect generated deb archives");

    TempDir temp("empty-explicit-deb");
    auto build = temp.path / "build";
    fs::create_directories(build);
    auto output = temp.path / "empty.deb";

    REQUIRE_FALSE(pulp::ship::create_deb("Empty", "1.0.0", build.string(), output.string(),
                                         "Pulp Tests", {}));
    REQUIRE_FALSE(fs::exists(output));
    REQUIRE_FALSE(fs::exists(build / "deb-staging"));
}

TEST_CASE("Linux packaging tarballs treat bundle names as data", "[ship][linux-package]") {
    TempDir temp("tarball-shell-metacharacters");
    auto build = temp.path / "build";
    auto marker_name = temp.path.filename().string() + "-tar-injection-marker";
    auto marker = fs::current_path() / marker_name;
    fs::remove(marker);
    auto bundle = build / "VST3" / (std::string("Evil\"; touch ") + marker_name + "; #.vst3");
    write_file(bundle / "Contents" / "module.txt", "vst3");

    auto output = temp.path / "safe.tar.gz";
    REQUIRE(pulp::ship::create_tar_gz("Evil", build.string(), output.string(), {bundle.string()}));
    REQUIRE(fs::is_regular_file(output));
    const bool marker_created = fs::exists(marker);
    fs::remove(marker);
    REQUIRE_FALSE(marker_created);
}

TEST_CASE("Linux packaging tarball path fails closed without plugin formats",
          "[ship][linux-package]") {
    TempDir temp("empty-tarball");
    auto build = temp.path / "build";
    fs::create_directories(build);
    write_file(build / "notes.txt", "not a plugin bundle");

    auto output = temp.path / "empty.tar.gz";
    REQUIRE_FALSE(pulp::ship::create_tar_gz("Empty", build.string(), output.string()));
    REQUIRE_FALSE(fs::exists(output));
}

TEST_CASE("Linux packaging tarballs support LV2-only bundles",
          "[ship][linux-package]") {
    TempDir temp("lv2-tarball");
    auto build = temp.path / "build";
    write_file(build / "LV2" / "Pad.lv2" / "manifest.ttl", "manifest");
    write_file(build / "LV2" / "Pad.lv2" / "dsp.so", "binary");
    write_file(build / "Docs" / "readme.txt", "not packaged");

    auto output = temp.path / "lv2.tar.gz";
    REQUIRE(pulp::ship::create_tar_gz("Pad", build.string(), output.string()));
    REQUIRE(fs::is_regular_file(output));
    REQUIRE(fs::file_size(output) > 0);

    auto listing = run_sh("tar tzf " + quote(output));
    REQUIRE(listing.exit_code == 0);
    REQUIRE_THAT(listing.stdout_output, ContainsSubstring("LV2/Pad.lv2/manifest.ttl"));
    REQUIRE_THAT(listing.stdout_output, ContainsSubstring("LV2/Pad.lv2/dsp.so"));
    REQUIRE(listing.stdout_output.find("VST3/") == std::string::npos);
    REQUIRE(listing.stdout_output.find("CLAP/") == std::string::npos);
    REQUIRE(listing.stdout_output.find("Docs/readme.txt") == std::string::npos);

    auto extract = temp.path / "extract";
    fs::create_directories(extract);
    auto unpack = run_sh("tar xzf " + quote(output) + " -C " + quote(extract));
    REQUIRE(unpack.exit_code == 0);
    REQUIRE(read_file(extract / "LV2" / "Pad.lv2" / "manifest.ttl") == "manifest");
    REQUIRE(read_file(extract / "LV2" / "Pad.lv2" / "dsp.so") == "binary");
    REQUIRE_FALSE(fs::exists(extract / "Docs" / "readme.txt"));
}

TEST_CASE("Linux packaging tarballs preserve nested plugin payloads only",
          "[ship][linux-package]") {
    TempDir temp("nested-plugin-payloads");
    auto build = temp.path / "build";
    write_file(build / "VST3" / "Nested.vst3" / "Contents" / "Resources" / "preset.json", "preset");
    write_file(build / "CLAP" / "Nested.clap" / "resources" / "skin.png", "png");
    write_file(build / "LV2" / "Nested.lv2" / "resources" / "manifest.ttl", "ttl");
    write_file(build / "vst3" / "lowercase.vst3", "ignored");
    write_file(build / "Other" / "Nested.vst3", "ignored");

    auto output = temp.path / "nested.tar.gz";
    REQUIRE(pulp::ship::create_tar_gz("Nested", build.string(), output.string()));

    auto extract = temp.path / "extract";
    fs::create_directories(extract);
    auto unpack = run_sh("tar xzf " + quote(output) + " -C " + quote(extract));
    REQUIRE(unpack.exit_code == 0);

    REQUIRE(read_file(extract / "VST3" / "Nested.vst3" / "Contents" / "Resources" / "preset.json") == "preset");
    REQUIRE(read_file(extract / "CLAP" / "Nested.clap" / "resources" / "skin.png") == "png");
    REQUIRE(read_file(extract / "LV2" / "Nested.lv2" / "resources" / "manifest.ttl") == "ttl");
    REQUIRE_FALSE(fs::exists(extract / "vst3" / "lowercase.vst3"));
    REQUIRE_FALSE(fs::exists(extract / "Other" / "Nested.vst3"));
}

TEST_CASE("Linux packaging tarballs preserve format directory boundaries",
          "[ship][linux-package]") {
    TempDir temp("format-boundaries");
    auto build = temp.path / "build";
    write_file(build / "VST3" / "Format.vst3" / "Contents" / "module.txt", "vst3");
    write_file(build / "CLAP" / "Format.clap", "clap");
    write_file(build / "LV2" / "Format.lv2" / "manifest.ttl", "lv2");
    write_file(build / "VST3.backup" / "Old.vst3" / "Contents" / "module.txt", "old");
    write_file(build / "CLAP.tmp" / "Old.clap", "old");
    write_file(build / "LV2-disabled" / "Old.lv2" / "manifest.ttl", "old");

    auto output = temp.path / "format-boundaries.tar.gz";
    REQUIRE(pulp::ship::create_tar_gz("Format", build.string(), output.string()));

    auto listing = run_sh("tar tzf " + quote(output));
    REQUIRE(listing.exit_code == 0);
    REQUIRE_THAT(listing.stdout_output,
                 ContainsSubstring("VST3/Format.vst3/Contents/module.txt"));
    REQUIRE_THAT(listing.stdout_output, ContainsSubstring("CLAP/Format.clap"));
    REQUIRE_THAT(listing.stdout_output, ContainsSubstring("LV2/Format.lv2/manifest.ttl"));
    REQUIRE(listing.stdout_output.find("VST3.backup") == std::string::npos);
    REQUIRE(listing.stdout_output.find("CLAP.tmp") == std::string::npos);
    REQUIRE(listing.stdout_output.find("LV2-disabled") == std::string::npos);
}

TEST_CASE("Linux packaging tarballs preserve empty declared format directories",
          "[ship][linux-package]") {
    TempDir temp("empty-format-directories");
    auto build = temp.path / "build";
    fs::create_directories(build / "VST3");
    fs::create_directories(build / "CLAP");
    write_file(build / "Docs" / "ignored.txt", "ignored");

    auto output = temp.path / "empty-formats.tar.gz";
    REQUIRE(pulp::ship::create_tar_gz("EmptyFormats", build.string(), output.string()));
    REQUIRE(fs::is_regular_file(output));
    REQUIRE(fs::file_size(output) > 0);

    auto listing = run_sh("tar tzf " + quote(output));
    REQUIRE(listing.exit_code == 0);
    REQUIRE_THAT(listing.stdout_output, ContainsSubstring("VST3/"));
    REQUIRE_THAT(listing.stdout_output, ContainsSubstring("CLAP/"));
    REQUIRE(listing.stdout_output.find("LV2/") == std::string::npos);
    REQUIRE(listing.stdout_output.find("Docs/ignored.txt") == std::string::npos);
}

TEST_CASE("Linux packaging tarball command quotes paths with spaces",
          "[ship][linux-package]") {
    TempDir temp("space-tarball");
    auto build = temp.path / "build with spaces";
    write_file(build / "VST3" / "Space Echo.vst3" / "Contents" / "module.txt", "vst3");
    write_file(build / "CLAP" / "Space Echo.clap", "clap");
    write_file(build / "LV2" / "Space Echo.lv2" / "manifest.ttl", "lv2");
    write_file(build / "Docs" / "readme.txt", "not packaged");

    auto output = temp.path / "plugins with spaces.tar.gz";
    REQUIRE(pulp::ship::create_tar_gz("Space Echo", build.string(), output.string()));
    REQUIRE(fs::is_regular_file(output));
    REQUIRE(fs::file_size(output) > 0);

    auto listing = run_sh("tar tzf " + quote(output));
    REQUIRE(listing.exit_code == 0);
    REQUIRE_THAT(listing.stdout_output,
                 ContainsSubstring("VST3/Space Echo.vst3/Contents/module.txt"));
    REQUIRE_THAT(listing.stdout_output, ContainsSubstring("CLAP/Space Echo.clap"));
    REQUIRE_THAT(listing.stdout_output, ContainsSubstring("LV2/Space Echo.lv2/manifest.ttl"));
    REQUIRE(listing.stdout_output.find("Docs/readme.txt") == std::string::npos);

    auto extract = temp.path / "extract with spaces";
    fs::create_directories(extract);
    auto unpack = run_sh("tar xzf " + quote(output) + " -C " + quote(extract));
    REQUIRE(unpack.exit_code == 0);
    REQUIRE(read_file(extract / "VST3" / "Space Echo.vst3" / "Contents" / "module.txt") == "vst3");
    REQUIRE(read_file(extract / "CLAP" / "Space Echo.clap") == "clap");
    REQUIRE(read_file(extract / "LV2" / "Space Echo.lv2" / "manifest.ttl") == "lv2");
}

TEST_CASE("Linux packaging tarball failures do not leave partial archives",
          "[ship][linux-package]") {
    TempDir temp("tarball-failures");

    auto missing_build_output = temp.path / "missing-build.tar.gz";
    REQUIRE_FALSE(pulp::ship::create_tar_gz("Missing",
                                            (temp.path / "missing-build").string(),
                                            missing_build_output.string()));
    REQUIRE_FALSE(fs::exists(missing_build_output));

    auto build = temp.path / "build";
    write_file(build / "VST3" / "Broken.vst3" / "Contents" / "module.txt", "vst3");

    auto missing_parent_output = temp.path / "missing-parent" / "plugins.tar.gz";
    REQUIRE_FALSE(pulp::ship::create_tar_gz("Broken", build.string(),
                                            missing_parent_output.string()));
    REQUIRE_FALSE(fs::exists(missing_parent_output));
    REQUIRE(fs::is_regular_file(build / "VST3" / "Broken.vst3" / "Contents" / "module.txt"));
}

TEST_CASE("Linux packaging builds deb archives and removes staging",
          "[ship][linux-package]") {
    if (!command_available("dpkg-deb"))
        SKIP("dpkg-deb is required to inspect generated deb archives");

    TempDir temp("deb");
    auto build = temp.path / "build";
    write_file(build / "VST3" / "Meter.vst3" / "Contents" / "module.txt", "vst3");
    write_file(build / "CLAP" / "Meter.clap", "clap");
    write_file(build / "LV2" / "Meter.lv2" / "manifest.ttl", "lv2");

    auto output = temp.path / "meter.deb";
    REQUIRE(pulp::ship::create_deb("pulp-meter", "1.2.3", build.string(),
                                   output.string(), "Pulp Audio"));
    REQUIRE(fs::is_regular_file(output));
    REQUIRE(fs::file_size(output) > 0);
    REQUIRE_FALSE(fs::exists(build / "deb-staging"));

    auto control = run_sh("dpkg-deb --field " + quote(output));
    REQUIRE(control.exit_code == 0);
    REQUIRE_THAT(control.stdout_output, ContainsSubstring("Package: pulp-meter"));
    REQUIRE_THAT(control.stdout_output, ContainsSubstring("Version: 1.2.3"));
    REQUIRE_THAT(control.stdout_output,
                 ContainsSubstring("Architecture: " + pulp::ship::debian_architecture()));
    REQUIRE_THAT(control.stdout_output, ContainsSubstring("Maintainer: Pulp Audio"));
    REQUIRE_THAT(control.stdout_output, ContainsSubstring("Section: sound"));
    REQUIRE_THAT(control.stdout_output, ContainsSubstring("Priority: optional"));

    auto contents = run_sh("dpkg-deb --contents " + quote(output));
    REQUIRE(contents.exit_code == 0);
    REQUIRE_THAT(contents.stdout_output, ContainsSubstring("./usr/lib/vst3/Meter.vst3/Contents/module.txt"));
    REQUIRE_THAT(contents.stdout_output, ContainsSubstring("./usr/lib/clap/Meter.clap"));
    REQUIRE_THAT(contents.stdout_output, ContainsSubstring("./usr/lib/lv2/Meter.lv2/manifest.ttl"));
}

TEST_CASE("Linux packaging deb archives can carry metadata without plugin dirs",
          "[ship][linux-package]") {
    if (!command_available("dpkg-deb"))
        SKIP("dpkg-deb is required to inspect generated deb archives");

    TempDir temp("metadata-only-deb");
    auto build = temp.path / "build";
    fs::create_directories(build);
    write_file(build / "notes.txt", "not installed");

    auto output = temp.path / "metadata.deb";
    REQUIRE(pulp::ship::create_deb("pulp-empty", "0.0.1", build.string(),
                                   output.string(), "Pulp Tests"));
    REQUIRE(fs::is_regular_file(output));
    REQUIRE(fs::file_size(output) > 0);
    REQUIRE_FALSE(fs::exists(build / "deb-staging"));

    auto control = run_sh("dpkg-deb --field " + quote(output));
    REQUIRE(control.exit_code == 0);
    REQUIRE_THAT(control.stdout_output, ContainsSubstring("Package: pulp-empty"));
    REQUIRE_THAT(control.stdout_output, ContainsSubstring("Version: 0.0.1"));
    REQUIRE_THAT(control.stdout_output, ContainsSubstring("Maintainer: Pulp Tests"));
    REQUIRE_THAT(control.stdout_output, ContainsSubstring("Description: pulp-empty audio plugin"));

    auto contents = run_sh("dpkg-deb --contents " + quote(output));
    REQUIRE(contents.exit_code == 0);
    REQUIRE(contents.stdout_output.find("./usr/lib/vst3/") == std::string::npos);
    REQUIRE(contents.stdout_output.find("./usr/lib/clap/") == std::string::npos);
    REQUIRE(contents.stdout_output.find("./usr/lib/lv2/") == std::string::npos);
    REQUIRE(contents.stdout_output.find("notes.txt") == std::string::npos);
}

TEST_CASE("Linux packaging deb failures remove staging and preserve inputs",
          "[ship][linux-package]") {
    if (!command_available("dpkg-deb"))
        SKIP("dpkg-deb is required to inspect generated deb archives");

    TempDir temp("deb-failure-cleanup");
    auto build = temp.path / "build";
    write_file(build / "CLAP" / "Failure.clap", "clap");

    auto output = temp.path / "missing-parent" / "failure.deb";
    REQUIRE_FALSE(pulp::ship::create_deb("pulp-failure", "1.0.0", build.string(),
                                         output.string(), "Pulp Tests"));
    REQUIRE_FALSE(fs::exists(output));
    REQUIRE_FALSE(fs::exists(build / "deb-staging"));
    REQUIRE(fs::is_regular_file(build / "CLAP" / "Failure.clap"));
    REQUIRE(read_file(build / "CLAP" / "Failure.clap") == "clap");
}

TEST_CASE("Linux packaging deb generation removes stale staging before writing",
          "[ship][linux-package]") {
    if (!command_available("dpkg-deb"))
        SKIP("dpkg-deb is required to inspect generated deb archives");

    TempDir temp("deb-stale-staging");
    auto build = temp.path / "build";
    write_file(build / "deb-staging" / "stale.txt", "must be removed");
    write_file(build / "VST3" / "Fresh.vst3" / "Contents" / "module.txt", "fresh");

    auto output = temp.path / "fresh.deb";
    REQUIRE(pulp::ship::create_deb("pulp-fresh", "9.8.7", build.string(),
                                   output.string(), "Pulp Tests"));
    REQUIRE_FALSE(fs::exists(build / "deb-staging"));

    auto contents = run_sh("dpkg-deb --contents " + quote(output));
    REQUIRE(contents.exit_code == 0);
    REQUIRE_THAT(contents.stdout_output,
                 ContainsSubstring("./usr/lib/vst3/Fresh.vst3/Contents/module.txt"));
    REQUIRE(contents.stdout_output.find("stale.txt") == std::string::npos);
}

TEST_CASE("Linux packaging deb preserves recursive plugin directories only",
          "[ship][linux-package]") {
    if (!command_available("dpkg-deb"))
        SKIP("dpkg-deb is required to inspect generated deb archives");

    TempDir temp("deb-recursive-plugin-dirs");
    auto build = temp.path / "build";
    write_file(build / "VST3" / "Nested.vst3" / "Contents" / "Resources" / "preset.json", "preset");
    write_file(build / "CLAP" / "Nested.clap" / "resources" / "skin.png", "png");
    write_file(build / "LV2" / "Nested.lv2" / "resources" / "manifest.ttl", "ttl");
    write_file(build / "vst3" / "lowercase.vst3", "ignored");
    write_file(build / "Docs" / "manual.txt", "ignored");

    auto output = temp.path / "nested.deb";
    REQUIRE(pulp::ship::create_deb("pulp-nested", "2.0.0", build.string(),
                                   output.string(), "Pulp Tests"));
    REQUIRE_FALSE(fs::exists(build / "deb-staging"));

    auto contents = run_sh("dpkg-deb --contents " + quote(output));
    REQUIRE(contents.exit_code == 0);
    REQUIRE_THAT(contents.stdout_output,
                 ContainsSubstring("./usr/lib/vst3/Nested.vst3/Contents/Resources/preset.json"));
    REQUIRE_THAT(contents.stdout_output,
                 ContainsSubstring("./usr/lib/clap/Nested.clap/resources/skin.png"));
    REQUIRE_THAT(contents.stdout_output,
                 ContainsSubstring("./usr/lib/lv2/Nested.lv2/resources/manifest.ttl"));
    REQUIRE(contents.stdout_output.find("lowercase.vst3") == std::string::npos);
    REQUIRE(contents.stdout_output.find("manual.txt") == std::string::npos);
}

TEST_CASE("Linux packaging deb control keeps package metadata literal",
          "[ship][linux-package]") {
    if (!command_available("dpkg-deb"))
        SKIP("dpkg-deb is required to inspect generated deb archives");

    TempDir temp("deb-metadata-literal");
    auto build = temp.path / "build";
    write_file(build / "CLAP" / "Literal.clap", "clap");

    auto output = temp.path / "literal.deb";
    REQUIRE(pulp::ship::create_deb("pulp-literal", "2026.5.28+coverage",
                                   build.string(), output.string(),
                                   "Pulp Tests"));
    REQUIRE_FALSE(fs::exists(build / "deb-staging"));

    auto control = run_sh("dpkg-deb --field " + quote(output));
    REQUIRE(control.exit_code == 0);
    REQUIRE_THAT(control.stdout_output, ContainsSubstring("Package: pulp-literal"));
    REQUIRE_THAT(control.stdout_output,
                 ContainsSubstring("Version: 2026.5.28+coverage"));
    REQUIRE_THAT(control.stdout_output, ContainsSubstring("Maintainer: Pulp Tests"));
    REQUIRE_THAT(control.stdout_output,
                 ContainsSubstring("Description: pulp-literal audio plugin"));

    auto contents = run_sh("dpkg-deb --contents " + quote(output));
    REQUIRE(contents.exit_code == 0);
    REQUIRE_THAT(contents.stdout_output, ContainsSubstring("./usr/lib/clap/Literal.clap"));
    REQUIRE(contents.stdout_output.find("./usr/lib/vst3/") == std::string::npos);
    REQUIRE(contents.stdout_output.find("./usr/lib/lv2/") == std::string::npos);
}

TEST_CASE("Debian package names come from product names", "[ship][linux-package]") {
    using pulp::ship::debian_package_name;
    REQUIRE(debian_package_name("pulp-meter") == "pulp-meter");
    REQUIRE(debian_package_name("Space Echo") == "space-echo");
    REQUIRE(debian_package_name("  Space_Echo (Mk II)! ") == "space-echo-mk-ii");
    REQUIRE(debian_package_name("Verb++ 2.1") == "verb++-2.1");
    REQUIRE(debian_package_name("T\xc3\xa9l\xc3\xa9") == "t-l");
    REQUIRE(debian_package_name("X").empty());
    REQUIRE(debian_package_name("\xe9\x9f\xb3").empty());
    REQUIRE(debian_package_name("").empty());
}

TEST_CASE("Linux packaging builds a deb for a product name with a space", "[ship][linux-package]") {
    if (!command_available("dpkg-deb"))
        SKIP("dpkg-deb is required to inspect generated deb archives");

    TempDir temp("deb-space");
    auto build = temp.path / "build";
    auto bundle = build / "CLAP" / "Space Echo.clap";
    write_file(bundle, "clap");

    auto output = temp.path / "Space Echo-1.0.0.deb";
    std::string message = "stale";
    REQUIRE(pulp::ship::create_deb("Space Echo", "1.0.0", build.string(), output.string(), "Pulp",
                                   {bundle.string()}, &message));
    REQUIRE(message.empty());
    auto control = run_sh("dpkg-deb --field " + quote(output));
    REQUIRE_THAT(control.stdout_output, ContainsSubstring("Package: space-echo\n"));
    REQUIRE_THAT(control.stdout_output, ContainsSubstring("Description: Space Echo audio plugin"));
    // Nothing in it links a library.
    REQUIRE(control.stdout_output.find("Depends:") == std::string::npos);
    auto contents = run_sh("dpkg-deb --contents " + quote(output));
    REQUIRE_THAT(contents.stdout_output, ContainsSubstring("root/root"));
}

TEST_CASE("Linux packaging deb depends on what its binaries link", "[ship][linux-package]") {
    if (!command_available("dpkg-deb") || !command_available("dpkg-shlibdeps"))
        SKIP("dpkg-deb and dpkg-shlibdeps are required");

    TempDir temp("deb-depends");
    auto build = temp.path / "build";
    auto bundle = build / "CLAP" / "Linked.clap";
    fs::create_directories(bundle.parent_path());
    fs::copy_file("/bin/ls", bundle); // any program that links the C library

    auto output = temp.path / "linked.deb";
    std::string message;
    REQUIRE(pulp::ship::create_deb("Linked", "1.0.0", build.string(), output.string(), "Pulp",
                                   {bundle.string()}, &message));
    REQUIRE(message.empty());
    auto depends = run_sh("dpkg-deb --field " + quote(output) + " Depends");
    REQUIRE_THAT(depends.stdout_output, ContainsSubstring("libc6"));
    auto contents = run_sh("dpkg-deb --contents " + quote(output));
    REQUIRE(contents.stdout_output.find("shlibdeps") == std::string::npos);
}

TEST_CASE("Linux packaging reports why a deb was not built", "[ship][linux-package]") {
    TempDir temp("deb-reason");
    auto build = temp.path / "build";
    auto bundle = build / "CLAP" / "Reason.clap";
    write_file(bundle, "clap");
    auto output = temp.path / "reason.deb";
    std::string message;

    REQUIRE_FALSE(pulp::ship::create_deb("!", "1.0.0", build.string(), output.string(), "Pulp",
                                         {bundle.string()}, &message));
    REQUIRE_THAT(message, ContainsSubstring("no Debian package name"));
    REQUIRE_FALSE(fs::exists(build / "deb-staging"));

    if (!command_available("dpkg-deb"))
        SKIP("dpkg-deb is required for the rest");
    REQUIRE_FALSE(pulp::ship::create_deb("Reason", "not a version", build.string(), output.string(),
                                         "Pulp", {bundle.string()}, &message));
    REQUIRE_THAT(message, ContainsSubstring("version"));
}

TEST_CASE("Linux packaging reports the host Debian architecture",
          "[ship][linux-package][issue-3327]") {
    // The .deb `Architecture:` field must reflect the build host, not the
    // historical hardcoded "amd64" — otherwise an arm64 build produces an
    // .deb that won't install on arm64.
    const std::string arch = pulp::ship::debian_architecture();
    REQUIRE_FALSE(arch.empty());
    REQUIRE((arch == "amd64" || arch == "arm64" || arch == "armhf" || arch == "i386"));

    auto machine = run_sh("uname -m");
    if (machine.exit_code == 0) {
        std::string m = machine.stdout_output;
        while (!m.empty() && (m.back() == '\n' || m.back() == '\r' || m.back() == ' '))
            m.pop_back();
        if (m == "x86_64") REQUIRE(arch == "amd64");
        else if (m == "aarch64" || m == "arm64") REQUIRE(arch == "arm64");
    }
}

TEST_CASE("Linux AppImage packaging fails closed on bad inputs",
          "[ship][linux-package][appimage]") {
    TempDir dir("appimage-bad");
    const auto out = dir.path / "out.AppImage";

    // Missing executable → honest false, regardless of appimagetool presence.
    REQUIRE_FALSE(pulp::ship::create_appimage(
        "App", "1.0.0", (dir.path / "does-not-exist").string(), out.string()));

    // Empty app name → honest false.
    auto exe = dir.path / "bin" / "App";
    write_file(exe, "#!/bin/sh\necho hi\n");
    REQUIRE_FALSE(pulp::ship::create_appimage("", "1.0.0", exe.string(), out.string()));

    // No AppImage should have been produced on the failure paths.
    REQUIRE_FALSE(fs::exists(out));
}

TEST_CASE("Linux AppImage packaging builds a real AppImage when appimagetool is present",
          "[ship][linux-package][appimage]") {
    if (!command_available("appimagetool")) {
        // No appimagetool on PATH → create_appimage must honest-fail (false),
        // not crash or leave a stray AppDir. The real round-trip is exercised
        // on the tartci VM where appimagetool is installed.
        TempDir dir("appimage-absent");
        auto exe = dir.path / "Demo";
        write_file(exe, "#!/bin/sh\nexit 0\n");
        const auto out = dir.path / "Demo.AppImage";
        REQUIRE_FALSE(pulp::ship::create_appimage("Demo", "1.0.0", exe.string(), out.string()));
        REQUIRE_FALSE(fs::exists(out));
        REQUIRE_FALSE(fs::exists(dir.path / "Demo.AppDir"));  // staging cleaned up
        SKIP("appimagetool not installed — honest-fail path verified");
    }

    TempDir dir("appimage-ok");
    auto exe = dir.path / "Demo";
    write_file(exe, "#!/bin/sh\nexit 0\n");
    const auto out = dir.path / "Demo.AppImage";

    REQUIRE(pulp::ship::create_appimage("Demo", "3.2.1", exe.string(), out.string()));
    REQUIRE(fs::exists(out));
    REQUIRE(fs::file_size(out) > 0);
    // The transient AppDir is removed after packaging.
    REQUIRE_FALSE(fs::exists(dir.path / "Demo.AppDir"));
}
